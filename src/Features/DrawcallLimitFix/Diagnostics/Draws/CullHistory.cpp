#include "CullHistory.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <deque>
#include <mutex>

namespace DCLF::Diagnostics::CullHistory
{
	namespace
	{
		// About 20 s at 120 frames a second.
		constexpr std::size_t kCapacity = 2400;
		// Frames before a row that make its baseline for the flags.
		constexpr std::size_t kBaseline = 60;
		// Rooted inputs without this frame's member result that count as a bad frame.
		constexpr std::uint32_t kStaleRows = 100;

		struct Ring
		{
			std::mutex lock;
			std::deque<CounterRow> rows;
		};
		Ring& Get()
		{
			static auto* ring = new Ring();  // never destroyed, so exit releases nothing
			return *ring;
		}

		const char* Window(std::uint32_t a_step, std::uint32_t a_start, std::uint32_t a_end)
		{
			return a_step < a_start ? "before" : (a_end != 0 && a_step > a_end ? "after" : "in");
		}

		constexpr const char* kReadme =
			"cull-history.csv: one row per main colour execution, from the last frames before the capture's end (up to 2400).\n"
			"window says whether the scene step is before, in or after the capture window. read=0 means the readback had been\n"
			"overwritten. The counters are BuildDrawsCS's for the main camera, all phases:\n"
			"  tested/culled/occluded: inputs tested, rejected by the frustum or portal stamps, and by the HZB.\n"
			"  drawn/drawn_p2: sequences written (phase 1 and colour) and by phase 2.\n"
			"  fade_tested/fade_hidden: phase 1 inputs under the fade test, and those it dropped.\n"
			"  member_stale_rooted/member_stale: phase 1 inputs under a fade root, and others, rejected because the member evaluation's\n"
			"  result was not this frame's. member_rejected: rejected by a result of this frame (including the frustum).\n"
			"flags: STALE (member_stale_rooted over 100: the member results were not written, or not visible to phase 1), and against the\n"
			"mean of the 60 read rows before: DRAWN-DROP (drawn under half), FADE-SPIKE, CULLED-SPIKE and OCCLUDED-SPIKE (over twice the\n"
			"mean plus 100). READBACK-REBUILT marks the first row after a graph build replaced the readback: frames just before it are\n"
			"missing. The log also notes each run of stale frames ('member results stale').\n";
	}

	void NoteCounters(const CounterRow& a_row)
	{
		auto& ring = Get();
		std::scoped_lock guard(ring.lock);
		if (ring.rows.size() >= kCapacity)
			ring.rows.pop_front();
		ring.rows.push_back(a_row);
		if (!a_row.read)
			return;
		// The log marks where phase 1 starts and stops finding the member results unwritten for objects under a fade root, so a
		// run shows the vanishing without a capture. Three rows in a row either way, so one late frame is not an episode.
		static std::uint32_t streak = 0;
		static bool open = false;
		static std::uint32_t openedAt = 0;
		const std::uint32_t stale = a_row.words[Draws::kCountMemberStaleRootedWord];
		const bool bad = stale > kStaleRows;
		streak = bad == open ? 0 : streak + 1;
		if (streak < 3)
			return;
		streak = 0;
		open = !open;
		if (open) {
			openedAt = a_row.renderFrame;
			logger::warn("[DCLF] member results stale: from render frame {} (stamp {}), {} rooted objects", a_row.renderFrame, a_row.stamp, stale);
		} else
			logger::warn("[DCLF] member results stale: ended at render frame {} after {} frames", a_row.renderFrame, a_row.renderFrame - openedAt);
	}

	std::vector<std::pair<std::string, std::string>> Files(std::uint32_t a_startStep, std::uint32_t a_endStep)
	{
		std::deque<CounterRow> rows;
		{
			auto& ring = Get();
			std::scoped_lock guard(ring.lock);
			rows = ring.rows;
		}
		using namespace Draws;
		std::string cull =
			"render_frame,scene_step,window,stamp,read,inputs,tested,culled,occluded,drawn,drawn_p2,fade_tested,fade_hidden,"
			"member_stale_rooted,member_stale,member_rejected,flags\n";
		// Running sums over the last kBaseline read rows, for the flags.
		constexpr std::uint32_t kWatched[] = { 0, kCountFadeHiddenWord, 1, 6 };
		std::array<double, std::size(kWatched)> sums{};
		std::deque<const CounterRow*> window;
		for (const auto& row : rows) {
			const auto& w = row.words;
			std::string flags = row.rebuilt ? "READBACK-REBUILT " : "";
			if (row.read && w[kCountMemberStaleRootedWord] > kStaleRows)
				flags += "STALE ";
			if (row.read && window.size() == kBaseline) {
				const auto mean = [&](std::size_t a_i) { return sums[a_i] / double(kBaseline); };
				if (mean(0) > 100.0 && w[0] < mean(0) * 0.5)
					flags += "DRAWN-DROP ";
				constexpr const char* kSpikes[] = { nullptr, "FADE-SPIKE ", "CULLED-SPIKE ", "OCCLUDED-SPIKE " };
				for (std::size_t i = 1; i < std::size(kWatched); ++i)
					if (w[kWatched[i]] > mean(i) * 2.0 + 100.0)
						flags += kSpikes[i];
			}
			if (!flags.empty())
				flags.pop_back();
			cull += fmt::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\n", row.renderFrame, row.sceneStep,
				Window(row.sceneStep, a_startStep, a_endStep), row.stamp, row.read ? 1 : 0, row.inputs, w[2], w[1], w[6], w[0], w[17],
				w[kCountFadeTestedWord], w[kCountFadeHiddenWord], w[kCountMemberStaleRootedWord], w[kCountMemberStaleWord],
				w[kCountMemberRejectedWord], flags);
			if (!row.read)
				continue;
			window.push_back(&row);
			for (std::size_t i = 0; i < std::size(kWatched); ++i)
				sums[i] += row.words[kWatched[i]];
			if (window.size() > kBaseline) {
				for (std::size_t i = 0; i < std::size(kWatched); ++i)
					sums[i] -= window.front()->words[kWatched[i]];
				window.pop_front();
			}
		}

		std::vector<std::pair<std::string, std::string>> files;
		files.emplace_back("cull-history.csv", std::move(cull));
		files.emplace_back("cull-history-README.txt", kReadme);
		return files;
	}
}
