#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"

#include "Diagnostics/Capture/Helpers.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalGraph.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalWalk.h"
#include "Globals.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Gpu/SceneTable.h"
#include "SceneRenderer/Gpu/SceneTreeQueries.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/ShadowCameras.h"
#include "State.h"

#include <ankerl/unordered_dense.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <map>
#include <mutex>

namespace DCLF::Features::Portals::History
{
	namespace
	{
		using ::DCLF::Portals::Context;
		using ::DCLF::Portals::ContextHold;
		using ::DCLF::Portals::DrawnWalk;

		// A 30 s window at 144 fps has about 4,300 frames.
		constexpr std::size_t kMaxFrames = 8192;
		// The program words held. A frame past it keeps its walk's rooms only.
		constexpr std::size_t kMaxWords = std::size_t(8) << 20;
		constexpr std::size_t kMaxRuns = 12;  // listed per root

		struct Root
		{
			const void* node = nullptr;  // a key
			RE::FormID owner = 0;
			std::string name;
			float bound[4]{};  // the scene record's world bound
			std::uint32_t program = 0;
			std::uint32_t flags = 0;  // NiAVObject flags (PortalModel::Visible's node flags)
		};

		struct View
		{
			std::uint64_t renderFrame = 0, generation = 0, roomsVersion = 0;
			::Snapshot::CameraView camera;
			std::shared_ptr<const DrawnWalk> drawn;
		};

		struct Recording
		{
			std::uint32_t capture = 0;
			std::map<std::uint64_t, std::vector<std::string>> roomNames;  // by rooms version
			std::vector<View> views;
			std::size_t viewsDropped = 0, words = 0;
			ContextHold walked;          // the first drawn walk's context
			std::size_t walkedView = 0;  // its view
			ContextHold judged;          // the roots' context
			std::vector<Root> roots;

			std::span<const std::string> NamesOf(const Context& a_context) const
			{
				const auto it = roomNames.find(a_context.roomsGeneration);
				return it != roomNames.end() ? std::span<const std::string>(it->second) : std::span<const std::string>();
			}
		};

		std::mutex mutex;
		std::shared_ptr<Recording> current;  // the recording window's, null outside it

		template <class F>
		void WithRecording(F&& a_add)
		{
			std::lock_guard lock(mutex);
			if (current && Active())
				a_add(*current);
		}

		/** @brief The render frame's context. Render thread. */
		ContextHold HeldContext() { return std::static_pointer_cast<const Context>(TicketPartHeld(TicketPart::Portals)); }

		enum class Cull : std::uint8_t
		{
			Visible,
			NotReached,  // the walk did not reach its room
			Program,     // its room's portal or occluder tests
			Other,       // cull mode 2, a zero radius, the view planes, an encoding that isn't valid
			Count
		};
		using Tally = std::array<std::uint32_t, static_cast<std::size_t>(Cull::Count)>;

		std::uint32_t Of(const Tally& a_tally, Cull a_cull) { return a_tally[static_cast<std::size_t>(a_cull)]; }
		std::uint32_t InView(const Tally& a_tally) { return a_tally[0] + a_tally[1] + a_tally[2] + a_tally[3]; }

		/** @brief Without a program the culls use the view planes alone, which TestRoots has tested. */
		bool Draws(const PortalModel::Verdict& a_verdict) { return a_verdict.visible != 0; }

		Cull CullOf(const PortalModel::Verdict& a_verdict)
		{
			using R = PortalModel::Reason;
			return Draws(a_verdict) ? Cull::Visible : a_verdict.reason == R::kNotReached ? Cull::NotReached :
			                                      a_verdict.reason == R::kRejected       ? Cull::Program :
			                                                                               Cull::Other;
		}

		/** @brief Consecutive frames with the same answer, of those that have the root in the drawn view. */
		struct Run
		{
			std::uint64_t first = 0, last = 0;
			PortalModel::Verdict verdict;
			std::string why;
		};
		struct RootTrack
		{
			Tally tally{};
			std::vector<Run> runs;
			std::size_t runsLeftOut = 0;
		};
		struct ViewCounts
		{
			const char* skipped = nullptr;  // why no root was tested
			Tally tally{};
		};

		void TestRoots(const Recording& a_r, const View& a_view, ViewCounts& a_counts, std::vector<RootTrack>& a_tracks)
		{
			if (!a_view.drawn)
				a_counts.skipped = "no walk at the drawn camera";
			else if (!a_r.judged)
				a_counts.skipped = "no roots";
			else if (a_view.roomsVersion != a_r.judged->roomsGeneration)
				a_counts.skipped = "the rooms changed since the roots were judged";
			else if (a_view.drawn->words.empty())
				a_counts.skipped = "words not held";
			if (a_counts.skipped)
				return;
			const auto& eye = a_view.camera.position;
			ShadowCameras::Planes planes;
			ShadowCameras::FrustumPlanes(a_view.camera.frustum, ::DCLF::Portals::CameraWorld(a_view.camera.rotation, eye), planes);
			const std::span<const std::uint32_t> words(a_view.drawn->words);
			for (std::size_t i = 0; i < a_r.roots.size(); ++i) {
				const auto& root = a_r.roots[i];
				const float radius = root.bound[3], centre[3] = { root.bound[0], root.bound[1], root.bound[2] };
				if (radius <= 0.0f || !ShadowCameras::SphereInside(centre, radius, planes))
					continue;
				PortalModel::Verdict verdict;
				bool lowered = true;
				try {
					verdict = PortalModel::Visible(words, root.program, centre, radius, root.flags);
				} catch (const std::exception&) {
					lowered = false;
					verdict.visible = 0;  // the GPU rejects the bound
				}
				auto& track = a_tracks[i];
				const auto cull = static_cast<std::size_t>(CullOf(verdict));
				++a_counts.tally[cull];
				++track.tally[cull];
				auto& runs = track.runs;
				if (!runs.empty() && runs.back().verdict.visible == verdict.visible && runs.back().verdict.reason == verdict.reason &&
					runs.back().verdict.detail == verdict.detail && runs.back().last + 1 >= a_view.renderFrame) {
					runs.back().last = a_view.renderFrame;
				} else if (runs.size() < kMaxRuns) {
					std::string why = "encoding not lowered";
					if (lowered)
						PortalViews::Visible(words, root.program, centre, radius, root.flags, why);
					runs.push_back({ a_view.renderFrame, a_view.renderFrame, verdict, std::move(why) });
				} else
					++track.runsLeftOut;
			}
		}

		std::string ViewsCsv(const Recording& a_r, const std::vector<ViewCounts>& a_counts)
		{
			std::string out =
				"render_frame,generation,rooms_version,eye_x,eye_y,eye_z,forward_x,forward_y,forward_z,drawn_walk,unbound_reached,rooms_reached,"
				"roots_in_view,visible,culled_not_reached,culled_program,culled_other,not_tested\n";
			auto it = std::back_inserter(out);
			for (std::size_t v = 0; v < a_r.views.size(); ++v) {
				const auto& view = a_r.views[v];
				const auto& eye = view.camera.position;
				const auto& r = view.camera.rotation.entry;
				fmt::format_to(it, "{},{},{},{:.1f},{:.1f},{:.1f},{:.4f},{:.4f},{:.4f},", view.renderFrame, view.generation, view.roomsVersion, eye.x,
					eye.y, eye.z, r[0][0], r[1][0], r[2][0]);
				if (view.drawn)
					fmt::format_to(it, "1,{},{},", view.drawn->unbound ? 1 : 0, view.drawn->reached.empty() ? "-" : fmt::format("{}", fmt::join(view.drawn->reached, ";")));
				else
					out += "0,,,";
				const auto& t = a_counts[v].tally;
				if (a_counts[v].skipped)
					fmt::format_to(it, ",,,,,{}\n", a_counts[v].skipped);
				else
					fmt::format_to(it, "{},{},{},{},{},\n", InView(t), Of(t, Cull::Visible), Of(t, Cull::NotReached), Of(t, Cull::Program), Of(t, Cull::Other));
			}
			return out;
		}

		std::string RootsText(const Recording& a_r, const std::vector<RootTrack>& a_tracks)
		{
			std::string out = fmt::format("DCLF capture {}: {} fade roots with their portal programs, judged once in the window.\n", a_r.capture, a_r.roots.size());
			if (!a_r.judged)
				return out + "None: no frame of the window judged every root.\n";
			const auto& context = *a_r.judged;
			const auto names = a_r.NamesOf(context);
			const auto line = [&](std::size_t a_index) {
				const auto& root = a_r.roots[a_index];
				const auto& b = root.bound;
				const auto& t = a_tracks[a_index].tally;
				std::string text = fmt::format("'{}' {} of {:08X} ({:.0f} {:.0f} {:.0f}) r {:.0f}, flags {:#x}: {}, program {}", root.name, root.node, root.owner, b[0], b[1],
					b[2], b[3], root.flags, ProgramName(context, names, root.program), root.program == kPortalNoProgram ? std::string("none") : std::to_string(root.program));
				if (InView(t))
					text += fmt::format("; in view {} frames: visible {}, not reached {}, program {}, other {}", InView(t), Of(t, Cull::Visible), Of(t, Cull::NotReached),
						Of(t, Cull::Program), Of(t, Cull::Other));
				return text + '\n';
			};
			const auto section = [&](std::string_view a_title, bool a_runs, auto&& a_listed) {
				std::string lines;
				std::size_t count = 0;
				for (std::size_t i = 0; i < a_tracks.size(); ++i) {
					if (!a_listed(i))
						continue;
					++count;
					lines += line(i);
					if (!a_runs)
						continue;
					for (const auto& run : a_tracks[i].runs)
						lines += fmt::format("    frames {}-{}: {} ({})\n", run.first, run.last, Draws(run.verdict) ? "visible" : "culled", run.why);
					if (a_tracks[i].runsLeftOut)
						lines += fmt::format("    ... {} more changes\n", a_tracks[i].runsLeftOut);
				}
				out += fmt::format("\n[{}: {}]\n{}", a_title, count, lines);
			};
			section("placed in a room that does not hold their bound's centre", false, [&](std::size_t a_index) {
				const auto& root = a_r.roots[a_index];
				const auto* graph = context.graph.get();
				return graph && root.program >= 1 && root.program <= graph->rooms.size() && graph->rooms[root.program - 1] &&
				       !graph->RoomHolds(graph->rooms[root.program - 1], root.bound);
			});
			section("visible in some frames and culled in others, while in the drawn view", true, [&](std::size_t a_index) {
				const auto& t = a_tracks[a_index].tally;
				return Of(t, Cull::Visible) && Of(t, Cull::Visible) < InView(t);
			});
			section("every root", false, [](std::size_t) { return true; });
			return out;
		}

		std::string WalkFile(const Recording& a_r)
		{
			if (!a_r.walked)
				return "No frame of the window walked a portal graph at its drawn camera.\n";
			const auto& view = a_r.views[a_r.walkedView];
			const auto camera = ::DCLF::Portals::CameraBytes(view.camera);
			return fmt::format("DCLF capture {}: the portal walk render frame {} drew with.\n", a_r.capture, view.renderFrame) +
			       PortalWalk::Text(*a_r.walked, camera.data(), view.drawn->words, a_r.NamesOf(*a_r.walked));
		}

		constexpr std::string_view kReadme =
			"The portal culling of the capture's window. Rooms are the portal graph's room indices, -1 for a room not in its list. Program 0 is\n"
			"unbound space's, then one per room, one per portal shared node, and the always-render children's.\n"
			"\n"
			"walk.txt   the walk the window's first frame drew with, walked again: the graph's rooms and portals, each step, the occluders, and\n"
			"           every program with its tests and plane sets.\n"
			"views.csv  every render frame: the drawn camera, the rooms its walk reached, and the roots in its view by their programs' answer.\n"
			"           generation names the game update's context, rooms_version changes with the graph's lists.\n"
			"roots.txt  every fade root with its program: first those placed in a room that does not hold them, then those that changed between\n"
			"           visible and culled while in the drawn view, with the frames and the reason. The test is PortalPrograms.hlsli's on the\n"
			"           CPU. \"op N\" is walk.txt's, while the graph is the same. Bounds are from the judge's frame, so a moving root's are too.\n";

		class PortalSection final : public ::Diagnostics::Capture::Contributor
		{
		public:
			void Begin(::Diagnostics::Capture::Context& a_context) override
			{
				auto recording = std::make_shared<Recording>();
				recording->capture = a_context.Id();
				recording->views.reserve(1024);
				{
					std::lock_guard lock(mutex);
					current = std::move(recording);
				}
				Detail::recording.store(true, std::memory_order_release);
				Detail::rootsWanted.store(true, std::memory_order_release);
				// Last: it has every root judged again.
				Detail::window.store(a_context.Id(), std::memory_order_release);
			}
			void End(::Diagnostics::Capture::Context&) override
			{
				Detail::rootsWanted.store(false, std::memory_order_release);
				Detail::recording.store(false, std::memory_order_release);
				std::lock_guard lock(mutex);
				taken = std::exchange(current, nullptr);
			}
			void Cancel() override
			{
				Detail::rootsWanted.store(false, std::memory_order_release);
				Detail::recording.store(false, std::memory_order_release);
				std::lock_guard lock(mutex);
				current.reset();
				taken.reset();
			}
			bool Armed() const override { return Active(); }
			void Write(::Diagnostics::Capture::Writer& a_writer) override
			{
				const auto recording = std::exchange(taken, nullptr);
				if (!recording)
					return;
				const auto& r = *recording;
				std::vector<ViewCounts> counts(r.views.size());
				std::vector<RootTrack> tracks(r.roots.size());
				for (std::size_t v = 0; v < r.views.size(); ++v)
					TestRoots(r, r.views[v], counts[v], tracks);
				std::string readme(kReadme);
				if (r.viewsDropped)
					readme += fmt::format("\nThis capture left out {} frames past {}.\n", r.viewsDropped, kMaxFrames);
				a_writer.Text("portals/README.txt", std::move(readme));
				a_writer.Text("portals/walk.txt", WalkFile(r));
				a_writer.Text("portals/views.csv", ViewsCsv(r, counts));
				a_writer.Text("portals/roots.txt", RootsText(r, tracks));
			}

		private:
			std::shared_ptr<Recording> taken;  // the ended window's, until the worker writes it
		};
	}

	void RegisterCapture() { ::Diagnostics::Capture::Register({ .name = "portals/" }, std::make_unique<PortalSection>()); }

	void NoteRooms(std::uint64_t a_version, std::span<const void* const> a_rooms)
	{
		WithRecording([&](Recording& a_r) {
			const auto [it, added] = a_r.roomNames.try_emplace(a_version);
			if (!added)
				return;
			for (const void* room : a_rooms) {
				const char* name = room ? static_cast<const RE::NiAVObject*>(room)->name.c_str() : nullptr;  // lifetime-ok: a room of the graph's list, in Build
				it->second.emplace_back(name ? name : "");
			}
		});
	}

	void NoteView(std::shared_ptr<const DrawnWalk> a_drawn)
	{
		const auto context = HeldContext();
		const auto& camera = ::Snapshot::FrameCamera::View();
		if (!context || !camera.valid)
			return;
		const std::uint64_t renderFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0;
		WithRecording([&](Recording& a_r) {
			if (a_r.views.size() >= kMaxFrames) {
				++a_r.viewsDropped;
				return;
			}
			if (a_drawn && !a_r.walked) {
				a_r.walked = context;
				a_r.walkedView = a_r.views.size();
			}
			// A still camera's frames share one walk.
			const bool counted = !a_r.views.empty() && a_r.views.back().drawn == a_drawn;
			if (a_drawn && !counted && a_r.words + a_drawn->words.size() > kMaxWords)
				a_drawn = std::make_shared<DrawnWalk>(DrawnWalk{ .generation = a_drawn->generation, .reached = a_drawn->reached, .unbound = a_drawn->unbound });
			else if (a_drawn && !counted)
				a_r.words += a_drawn->words.size();
			a_r.views.push_back({ renderFrame, context->generation, context->roomsGeneration, camera, std::move(a_drawn) });
		});
	}

	void NoteRoots(std::span<const void* const> a_roots, std::span<const std::uint32_t> a_programs)
	{
		auto context = HeldContext();
		// Without a graph every root is unbound. A later frame with one judges them all again.
		if (!context || !context->graph)
			return;
		const auto table = ScenePublish::NewestTable();
		std::vector<Root> roots(a_roots.size());
		for (std::size_t i = 0; i < a_roots.size(); ++i) {
			const auto* node = static_cast<const RE::NiAVObject*>(a_roots[i]);  // lifetime-ok: a root Core lists, as the judge reads it
			auto& root = roots[i];
			root.node = node;
			root.name = node->name.c_str() ? node->name.c_str() : "";
			root.program = a_programs[i];
			root.flags = Engine::FlagsOf(node);
			if (table)
				(void)table->BoundOf(node, root.bound);
			ScenePublish::ChainFacts facts;
			if (ScenePublish::ChainFactsOf(node, facts) == ScenePublish::ChainState::Known)
				root.owner = facts.ownerID;
		}
		WithRecording([&](Recording& a_r) {
			a_r.roots = std::move(roots);
			a_r.judged = std::move(context);
			Detail::rootsWanted.store(false, std::memory_order_release);
		});
	}

	std::string ProgramName(const Context& a_context, std::span<const std::string> a_roomNames, std::uint32_t a_program)
	{
		if (a_program == kPortalNoProgram)
			return "none";
		if (a_program == 0)
			return "unbound";
		if (a_program == a_context.alwaysRenderProgram)
			return "always-render";
		const std::size_t rooms = a_context.graph ? a_context.graph->rooms.size() : 0, room = a_program - 1;
		if (room < rooms)
			return fmt::format("room {} '{}'", room, room < a_roomNames.size() ? a_roomNames[room] : std::string());
		if (a_context.graph && room - rooms < a_context.graph->shared.size())
			return fmt::format("shared node {}", a_context.graph->shared[room - rooms].node);
		return fmt::format("program {}", a_program);
	}
}
