// The main camera's cull counts, always on: a row per colour run, for a capture's history/cull.csv.

#include "Diagnostics/Capture/Helpers.h"
#include "Diagnostics/History/History.h"
#include "DrawsState.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Observers.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Observe/Hooks.h"

#include <Render/Capture/RunRing.h>

#include <array>
#include <cstdint>
#include <string>
#include <utility>

namespace DCLF::Diagnostics
{
	namespace
	{
		struct CullColumn
		{
			const char* name;
			std::uint32_t word;
		};
		// tested to occluded: phase 1's inputs, those the frustum or the portals rejected, and those the HZB did. member_stale: rejected
		// because the member evaluation's result was not this frame's.
		constexpr std::array kCullColumns{ CullColumn{ "tested", Draws::kCountTestedWord }, CullColumn{ "culled", Draws::kCountCulledWord },
			CullColumn{ "occluded", Draws::kCountOccludedWord }, CullColumn{ "drawn", Draws::kCountDrawnWord }, CullColumn{ "drawn_p2", Draws::kCountDrawnPhaseTwoWord },
			CullColumn{ "member_stale", Draws::kCountMemberStaleWord } };

		struct CullRow
		{
			std::uint64_t renderFrame = 0;
			std::uint32_t sceneStep = 0, inputs = 0;
			std::array<std::uint32_t, kCullColumns.size()> counts{};
		};
		using CullRows = org::capture::LastValues<CullRow, 2048>;
		CullRows& CullRowRing()
		{
			// Never destroyed, so nothing is released at exit.
			static auto* const rows = new CullRows();
			return *rows;
		}

		std::string CullCsv()
		{
			std::string text = "render_frame,scene_step,inputs";
			for (const auto& column : kCullColumns)
				text += fmt::format(",{}", column.name);
			text += '\n';
			std::uint64_t lost = 0;
			for (const auto& row : CullRowRing().Read(lost)) {
				text += fmt::format("{},{},{}", row.renderFrame, row.sceneStep, row.inputs);
				for (const auto count : row.counts)
					text += fmt::format(",{}", count);
				text += '\n';
			}
			return text;
		}

		void NoteCullLatch(const CullLatchWritten& a_written)
		{
			DrawsState::Get().colourLatch = a_written.latch;
			if (!a_written.counts)
				return;
			const auto& words = *a_written.counts;
			CullRow row{ .renderFrame = a_written.counted.renderFrame, .sceneStep = a_written.counted.stamp, .inputs = a_written.counted.inputs };
			for (std::size_t c = 0; c < kCullColumns.size(); ++c)
				row.counts[c] = words[kCullColumns[c].word];
			CullRowRing().Push(row);
			// Rooted inputs without this frame's member result: the results were not written, or not visible to phase 1. Noted when it starts.
			constexpr std::uint32_t kStaleRows = 100;
			static bool stale = false;
			const std::uint32_t staleRows = words[Draws::kCountMemberStaleWord];
			const bool wasStale = std::exchange(stale, staleRows > kStaleRows);
			if (stale && !wasStale)
				::Diagnostics::History::Note(::Diagnostics::History::Kind::Skipped, "member results stale",
					fmt::format("{} rooted objects culled in render frame {}", staleRows, row.renderFrame));
		}
	}

	void InstallCullCounters()
	{
		Subscribe<CullLatchWritten>(&NoteCullLatch);
		namespace Capture = ::Diagnostics::Capture;
		Capture::RegisterRing({ .name = "history/cull.csv" }, [](const Capture::Keys&, const Capture::Keys&) {
			return Capture::Files{ { .name = "history/cull.csv", .text = CullCsv() } };
		});
	}
}
