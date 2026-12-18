// The diagnostic capture's portal history: the rows producers add while the window records, and the portals/ folder's files.

#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"

#include "Snapshot/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Features/Portals/DrawnView.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <numbers>

namespace DCLF::Features::Portals::History
{
	namespace
	{
		// The most rows kept of each kind. A 30 s window at 144 fps has about 4,300 frames.
		constexpr std::size_t kMaxFrames = 8192;
		constexpr std::size_t kMaxLightRows = 1 << 16;
		constexpr std::size_t kMaxLines = 4096;
		constexpr std::size_t kMaxGraphs = 16;
		// The held contexts' program words. Dragonsreach's walk encodes a few thousand words; past this a frame's roots are not evaluated.
		constexpr std::size_t kMaxContextWords = std::size_t(8) << 20;
		constexpr std::size_t kTimeline = 256;
		// roots.txt's lines per section, and the runs listed per root.
		constexpr std::size_t kMaxRootLines = 4000;
		constexpr std::size_t kMaxRuns = 12;
	}

	struct Recording
	{
		std::uint32_t capture = 0;
		std::vector<WalkRow> walks;
		ankerl::unordered_dense::map<std::uint64_t, ::DCLF::Portals::ContextHold> contexts;
		std::size_t contextWords = 0, contextsDropped = 0;
		std::vector<std::string> graphs, boundChanges;
		std::size_t graphsDropped = 0, boundChangesDropped = 0;
		bool rootsSet = false;
		std::vector<RootRecord> roots;
		const void* rootRooms = nullptr;
		const void* rootShared = nullptr;
		std::uint64_t rootGeneration = 0;
		std::vector<ViewRow> views;
		struct PickFrame
		{
			std::uint64_t renderFrame = 0;
			std::uint32_t sceneFrame = 0;
			std::string source;
			std::vector<ShadowPick> picks;
		};
		std::vector<PickFrame> picks;
		struct LocalShadowFrame
		{
			std::uint64_t renderFrame = 0;
			std::uint32_t cacheFrame = 0;
			std::uint64_t inputs = 0;
			std::vector<LocalShadowRow> rows;
		};
		std::vector<LocalShadowFrame> localShadows;
		std::vector<LightRow> lights;
		std::size_t lightsDropped = 0;
		std::vector<std::string> strict;
		ankerl::unordered_dense::map<const void*, std::vector<std::int32_t>> strictLast;
		std::vector<std::string> timeline;
		std::size_t dropped = 0;  // walk, view, pick and local shadow rows past kMaxFrames
	};

	namespace
	{
		std::mutex mutex;
		std::shared_ptr<Recording> current;  // the recording window's, null outside it

		std::mutex timelineMutex;
		std::deque<std::string> timeline;
		std::uint64_t timelineTotal = 0;
		std::chrono::steady_clock::time_point timelineStart;

		/** @brief Runs a_add on the recording under the lock, when a window records. */
		template <class F>
		void WithRecording(F&& a_add)
		{
			std::lock_guard lock(mutex);
			if (current)
				a_add(*current);
		}

		std::string RoomList(const std::vector<std::int32_t>& a_rooms)
		{
			if (a_rooms.empty())
				return "-";
			std::string out;
			for (const auto room : a_rooms)
				out += fmt::format("{}{}", out.empty() ? "" : ";", room);
			return out;
		}

		std::vector<std::int32_t> Sorted(std::vector<std::int32_t> a_rooms)
		{
			std::ranges::sort(a_rooms);
			a_rooms.erase(std::unique(a_rooms.begin(), a_rooms.end()), a_rooms.end());
			return a_rooms;
		}

		bool Shares(const std::vector<std::int32_t>& a_a, const std::vector<std::int32_t>& a_b)
		{
			return std::ranges::any_of(a_a, [&](std::int32_t a_room) { return std::ranges::find(a_b, a_room) != a_b.end(); });
		}

		std::string Csv(std::string a_text)
		{
			std::ranges::replace(a_text, ',', ';');
			std::ranges::replace(a_text, '\n', ' ');
			return a_text;
		}

		float Degrees(const std::array<float, 3>& a_a, const std::array<float, 3>& a_b)
		{
			const float dot = a_a[0] * a_b[0] + a_a[1] * a_b[1] + a_a[2] * a_b[2];
			const float la = std::sqrt(a_a[0] * a_a[0] + a_a[1] * a_a[1] + a_a[2] * a_a[2]);
			const float lb = std::sqrt(a_b[0] * a_b[0] + a_b[1] * a_b[1] + a_b[2] * a_b[2]);
			if (la <= 0.0f || lb <= 0.0f)
				return 0.0f;
			return std::acos(std::clamp(dot / (la * lb), -1.0f, 1.0f)) * (180.0f / std::numbers::pi_v<float>);
		}

		float Distance(const std::array<float, 3>& a_a, const std::array<float, 3>& a_b)
		{
			const float dx = a_a[0] - a_b[0], dy = a_a[1] - a_b[1], dz = a_a[2] - a_b[2];
			return std::sqrt(dx * dx + dy * dy + dz * dz);
		}

		const char* WalkName(std::uint32_t a_walk)
		{
			switch (a_walk) {
			case PortalViews::kLightUntouched:
				return "untouched";
			case PortalViews::kLightBounds:
				return "bounds";
			case PortalViews::kLightWalked:
				return "walked";
			case PortalViews::kLightNoGraph:
				return "no graph";
			default:
				return "?";
			}
		}

		std::string WalksCsv(const Recording& a_r)
		{
			std::string out =
				"scene_frame,generation,graph,graph_version,graph_rooms,graph_portals,graph_occluders,engine_walk,eye_x,eye_y,eye_z,fwd_x,fwd_y,fwd_z,"
				"camera_room,unbound_reached,rooms_reached,popped,shared_reached,shared_nodes,program_words,reached\n";
			auto it = std::back_inserter(out);
			for (const auto& w : a_r.walks)
				fmt::format_to(it, "{},{},{},{},{},{},{},{},{:.1f},{:.1f},{:.1f},{:.4f},{:.4f},{:.4f},{},{},{},{},{},{},{},{}\n", w.sceneFrame, w.generation,
					w.graph, w.graphVersion, w.graphRooms, w.graphPortals, w.graphOccluders, w.engineWalk ? "kept" : "skipped", w.eye[0], w.eye[1], w.eye[2], w.forward[0],
					w.forward[1], w.forward[2], w.cameraRoom, w.unbound ? 1 : 0, w.reached.size(), w.popped, w.sharedReached, w.sharedNodes, w.programWords,
					RoomList(w.reached));
			return out;
		}

		/** @brief What one root's test gave in one frame where its bound was in the drawn view. */
		enum class Cull : std::uint8_t
		{
			Visible,
			ViewPlane,   // the programs' view planes: the drawn view saw past them
			NotReached,  // its room's program was not reached by the walk
			Program,     // its program's portal or occluder tests
			Other,       // cull mode 2, a zero radius, no program
		};

		struct Run
		{
			std::uint64_t first = 0, last = 0;
			std::string why;
		};

		struct RootTrack
		{
			std::uint32_t inView = 0, visible = 0, viewPlane = 0, notReached = 0, program = 0, other = 0;
			// Frames where the game camera's walk (the context's words) and the drawn camera's disagree: the game's culls it, or the drawn's.
			std::uint32_t gameOnly = 0, drawnOnly = 0;
			std::vector<Run> runs;  // consecutive frames with the same answer, in the drawn view only
			std::size_t runsLeftOut = 0;
			bool flipped = false;  // visible in one frame and culled in another while in the drawn view
		};

		struct ViewCounts
		{
			bool evaluated = false;
			const char* skipped = "";
			std::uint32_t inView = 0, visible = 0, viewPlane = 0, notReached = 0, program = 0, other = 0, gameOnly = 0, drawnOnly = 0;
		};

		/** @brief Tests every root against each frame's programs and drawn view. Fills a_counts per view row and a_tracks per root. */
		void EvaluateRoots(const Recording& a_r, std::vector<ViewCounts>& a_counts, std::vector<RootTrack>& a_tracks)
		{
			a_counts.assign(a_r.views.size(), {});
			a_tracks.assign(a_r.roots.size(), {});
			if (!a_r.rootsSet) {
				for (auto& c : a_counts)
					c.skipped = "no roots";
				return;
			}
			std::string why;
			for (std::size_t v = 0; v < a_r.views.size(); ++v) {
				const auto& view = a_r.views[v];
				auto& counts = a_counts[v];
				const auto context = a_r.contexts.find(view.generation);
				if (context == a_r.contexts.end() || !context->second) {
					counts.skipped = "context not held";
					continue;
				}
				if (context->second->rooms.get() != a_r.rootRooms || context->second->sharedPrograms.get() != a_r.rootShared) {
					counts.skipped = "rooms numbered otherwise than the judge's";
					continue;
				}
				counts.evaluated = true;
				ShadowCameras::Planes drawn;
				RE::NiTransform world;
				world.rotate = view.rotation;
				world.translate = { view.eye[0], view.eye[1], view.eye[2] };
				world.scale = 1.0f;
				ShadowCameras::FrustumPlanes(view.frustum, world, drawn);
				// The words the frame's upload carried: the drawn camera's walk in native, else the context's. The context's are the game
				// camera's walk, the replay a drawn walk is checked against.
				const std::span<const std::uint32_t> game(context->second->programs);
				const std::span<const std::uint32_t> words = view.drawn ? std::span<const std::uint32_t>(view.drawn->words) : game;
				for (std::size_t i = 0; i < a_r.roots.size(); ++i) {
					const auto& root = a_r.roots[i];
					const float centre[3] = { root.bound[0], root.bound[1], root.bound[2] };
					if (root.bound[3] <= 0.0f || !ShadowCameras::SphereInside(centre, root.bound[3], drawn))
						continue;
					auto& track = a_tracks[i];
					++counts.inView;
					++track.inView;
					int verdict = -1;
					PortalModel::Verdict detail;
					try {
						detail = PortalModel::Visible(words, root.program, centre, root.bound[3], root.flags);
						verdict = detail.visible;
						PortalViews::Visible(words, root.program, centre, root.bound[3], root.flags, why);
					} catch (const std::exception& e) {
						detail.reason = PortalModel::Reason::kNoProgram;
						why = fmt::format("encoding not lowered ({})", e.what());
					}
					using R = PortalModel::Reason;
					Cull cull = Cull::Other;
					if (verdict == 1)
						cull = Cull::Visible;
					else if (detail.reason == R::kViewPlane)
						cull = Cull::ViewPlane;
					else if (detail.reason == R::kNotReached)
						cull = Cull::NotReached;
					else if (detail.reason == R::kRejected)
						cull = Cull::Program;
					switch (cull) {
					case Cull::Visible:
						++counts.visible;
						++track.visible;
						break;
					case Cull::ViewPlane:
						++counts.viewPlane;
						++track.viewPlane;
						break;
					case Cull::NotReached:
						++counts.notReached;
						++track.notReached;
						break;
					case Cull::Program:
						++counts.program;
						++track.program;
						break;
					case Cull::Other:
						++counts.other;
						++track.other;
						break;
					}
					if (view.drawn) {
						int gameVerdict = -1;
						try {
							gameVerdict = PortalModel::Visible(game, root.program, centre, root.bound[3], root.flags).visible;
						} catch (const std::exception&) {
						}
						if (verdict == 1 && gameVerdict == 0) {
							++counts.gameOnly;
							++track.gameOnly;
						} else if (verdict == 0 && gameVerdict == 1) {
							++counts.drawnOnly;
							++track.drawnOnly;
						}
					}
					if (verdict == 1)
						why = "visible (" + why + ")";
					else if (verdict == -1)
						why = "no program (" + why + ")";
					auto& runs = track.runs;
					if (!runs.empty() && runs.back().why == why && runs.back().last + 1 >= view.renderFrame)
						runs.back().last = view.renderFrame;
					else if (runs.size() < kMaxRuns)
						runs.push_back({ view.renderFrame, view.renderFrame, why });
					else
						++track.runsLeftOut;
				}
			}
			for (auto& track : a_tracks)
				track.flipped = track.visible && track.visible < track.inView;
		}

		std::string ViewsCsv(const Recording& a_r, const std::vector<ViewCounts>& a_counts)
		{
			ankerl::unordered_dense::map<std::uint64_t, const WalkRow*> walks;
			for (const auto& w : a_r.walks)
				walks[w.generation] = &w;
			std::string out =
				"render_frame,generation,context_frame,walk_scene_frame,drawn_eye_x,drawn_eye_y,drawn_eye_z,drawn_fwd_x,drawn_fwd_y,drawn_fwd_z,"
				"look_past_walk_deg,eye_offset,camera_room,rooms_reached,drawn_walk,drawn_rooms_reached,drawn_walk_ms,roots_evaluated,roots_in_drawn_view,visible,"
				"culled_view_plane,culled_not_reached,culled_program,culled_other,culled_by_game_walk_only,culled_by_drawn_walk_only\n";
			auto it = std::back_inserter(out);
			for (std::size_t v = 0; v < a_r.views.size(); ++v) {
				const auto& view = a_r.views[v];
				const auto walk = walks.find(view.generation);
				const WalkRow* w = walk != walks.end() ? walk->second : nullptr;
				const float delta = w ? Degrees(w->forward, view.forward) : 0.0f;
				fmt::format_to(it, "{},{},{},{},{:.1f},{:.1f},{:.1f},{:.4f},{:.4f},{:.4f},", view.renderFrame, view.generation, view.contextFrame,
					w ? std::to_string(w->sceneFrame) : std::string(), view.eye[0], view.eye[1], view.eye[2], view.forward[0], view.forward[1], view.forward[2]);
				if (w)
					fmt::format_to(it, "{:.2f},{:.1f},{},{},", delta, Distance(w->eye, view.eye), w->cameraRoom, w->reached.size());
				else
					out += ",,,,";
				if (view.drawn)
					fmt::format_to(it, "1,{},{:.4f},", view.drawn->reached.size(), view.drawn->ms);
				else
					out += "0,,,";
				const auto& c = a_counts[v];
				if (c.evaluated)
					fmt::format_to(it, "1,{},{},{},{},{},{},{},{}\n", c.inView, c.visible, c.viewPlane, c.notReached, c.program, c.other, c.gameOnly, c.drawnOnly);
				else
					fmt::format_to(it, "0 ({}),,,,,,,,\n", c.skipped);
			}
			return out;
		}

		std::string RootLine(const RootRecord& a_root, const RootTrack& a_track)
		{
			std::string out = fmt::format(
				"'{}' {:#x} ({:.0f} {:.0f} {:.0f}) r {:.0f}: room {}{}, program {}, flags {:#x}; in the drawn view {} frames: visible {}, "
				"view plane {}, not reached {}, program {}, other {}; culled by the game walk only {}, by the drawn walk only {}",
				a_root.name, a_root.node, a_root.bound[0], a_root.bound[1], a_root.bound[2], a_root.bound[3], a_root.room, a_root.under,
				a_root.program == kPortalNoProgram ? std::string("none") : std::to_string(a_root.program), a_root.flags, a_track.inView, a_track.visible,
				a_track.viewPlane, a_track.notReached, a_track.program, a_track.other, a_track.gameOnly, a_track.drawnOnly);
			for (const auto& run : a_track.runs)
				out += fmt::format("\n    frames {}-{}: {}", run.first, run.last, run.why);
			if (a_track.runsLeftOut)
				out += fmt::format("\n    ... {} more runs", a_track.runsLeftOut);
			return out;
		}

		std::string RootsText(const Recording& a_r, const std::vector<ViewCounts>& a_counts, const std::vector<RootTrack>& a_tracks)
		{
			std::size_t evaluated = 0;
			std::map<std::string, std::size_t> skipped;
			for (const auto& c : a_counts) {
				if (c.evaluated)
					++evaluated;
				else
					++skipped[c.skipped];
			}
			std::string out = fmt::format(
				"DCLF capture {}: the dump's {} roots tested against each render frame's programs (the context its upload took) and its drawn camera.\n"
				"A root counts in a frame when its scene record's bound meets the drawn camera's frustum. The test is PortalPrograms.hlsli's on the CPU\n"
				"(PortalModel::Visible) with the root's program and node flags from the judge; bounds are the judge's, so a moving root's are its own then.\n"
				"The frame's programs are native's walk at the drawn camera (views.csv's drawn_walk), else the context's, the game camera's walk.\n"
				"view plane N: the programs' view planes missed it while the drawn camera saw it, which needs programs walked at another camera.\n"
				"Plane 0 is the near plane, 1 the far, 2 to 5 the sides. not reached: its room's program was not reached by the walk. program: a portal\n"
				"or occluder test rejected it (op N: roots.txt's program's records in portals.txt). A root in another room is culled by its portals\n"
				"rightly; the sections list what is never right (view plane), what changed between frames, and the replay: the same roots against\n"
				"the game camera's walk, where it and the drawn walk disagree. A cull the game walk makes and the drawn walk does not is one the game\n"
				"eye made wrongly.\n"
				"{} of {} render frames evaluated",
				a_r.capture, a_r.roots.size(), evaluated, a_r.views.size());
			for (const auto& [why, n] : skipped)
				out += fmt::format("; {} not: {}", n, why);
			out += ".\n";
			if (!a_r.rootsSet) {
				out += "No roots: no full judge ran after the window's portal dump (portals.txt says why).\n";
				return out;
			}
			std::vector<std::size_t> viewPlane, flipped, gameOnly, drawnOnly;
			for (std::size_t i = 0; i < a_tracks.size(); ++i) {
				if (a_tracks[i].viewPlane)
					viewPlane.push_back(i);
				if (a_tracks[i].flipped)
					flipped.push_back(i);
				if (a_tracks[i].gameOnly)
					gameOnly.push_back(i);
				if (a_tracks[i].drawnOnly)
					drawnOnly.push_back(i);
			}
			const auto section = [&](std::string_view a_title, const std::vector<std::size_t>& a_roots) {
				out += fmt::format("\n[{}: {} roots]\n", a_title, a_roots.size());
				std::size_t lines = 0;
				for (const auto i : a_roots) {
					if (lines++ >= kMaxRootLines) {
						out += fmt::format("... {} more roots\n", a_roots.size() - kMaxRootLines);
						break;
					}
					out += RootLine(a_r.roots[i], a_tracks[i]) + '\n';
				}
			};
			section("culled by the walk's view planes while in the drawn view", viewPlane);
			section("visible in some frames and culled in others while in the drawn view", flipped);
			section("replay: culled by the game camera's walk, visible by the drawn camera's, while in the drawn view", gameOnly);
			section("replay: culled by the drawn camera's walk, visible by the game camera's, while in the drawn view", drawnOnly);
			// Per room: the roots in the drawn view, and how often its program culled them.
			struct RoomTotal
			{
				std::uint32_t roots = 0, inView = 0, visible = 0, notReached = 0, program = 0, viewPlane = 0, other = 0, gameOnly = 0, drawnOnly = 0;
			};
			std::map<std::int64_t, RoomTotal> rooms;
			for (std::size_t i = 0; i < a_tracks.size(); ++i) {
				auto& t = rooms[a_r.roots[i].room];
				++t.roots;
				t.inView += a_tracks[i].inView;
				t.visible += a_tracks[i].visible;
				t.notReached += a_tracks[i].notReached;
				t.program += a_tracks[i].program;
				t.viewPlane += a_tracks[i].viewPlane;
				t.other += a_tracks[i].other;
				t.gameOnly += a_tracks[i].gameOnly;
				t.drawnOnly += a_tracks[i].drawnOnly;
			}
			out += "\n[per room: root-frames in the drawn view, by answer]\n";
			for (const auto& [room, t] : rooms)
				out += fmt::format("room {}: {} roots; {} in view: visible {}, not reached {}, program {}, view plane {}, other {}; game walk only {}, drawn walk only {}\n",
					room, t.roots, t.inView, t.visible, t.notReached, t.program, t.viewPlane, t.other, t.gameOnly, t.drawnOnly);
			return out;
		}

		std::string LightsCsv(const Recording& a_r)
		{
			std::string out =
				"scene_frame,selection,light,name,kind,strict,this_graph,x,y,z,radius,fade,verdict,walk,walk_unbound,dclf_walk_rooms,engine_rooms,placed_rooms,"
				"holding_rooms,engine_portals,slot,mask,flags\n";
			auto it = std::back_inserter(out);
			for (const auto& l : a_r.lights) {
				// The flags: what a reader looks for. STALE: a kept strict light's engine rooms are not its walk's (Light Limit Fix gates it by
				// the engine's). PLACE-DIFFERS: native's placement left rooms that are not the walk's. NOT-HOLDING: no engine room holds it.
				std::string flags;
				const bool walked = l.walk == PortalViews::kLightWalked || l.walk == PortalViews::kLightBounds;
				const auto engine = Sorted(l.engine), walk = Sorted(l.walked);
				const auto finalRooms = l.placedSet ? Sorted(l.placed) : engine;
				if (walked && engine != walk)
					flags += " ENGINE-DIFFERS";
				if (walked && std::string_view(l.verdict).starts_with("kept") && finalRooms != walk)
					flags += " STALE";
				if (l.placedSet && Sorted(l.placed) != walk && walked)
					flags += " PLACE-DIFFERS";
				if (!l.holding.empty() && !Shares(l.holding, finalRooms))
					flags += " NOT-HOLDING";
				fmt::format_to(it, "{},{},{},{},{},{},{},{:.0f},{:.0f},{:.0f},{:.0f},{:.2f},{},{},{},{},{},{},{},{},{},{},{}\n", l.sceneFrame, l.selection, l.light,
					Csv(l.name), l.kind, l.strict ? 1 : 0, l.thisGraph ? 1 : 0, l.position[0], l.position[1], l.position[2], l.radius, l.fade, l.verdict,
					WalkName(l.walk), l.walkUnbound ? 1 : 0, RoomList(l.walked), RoomList(l.engine), l.placedSet ? RoomList(l.placed) : std::string("not placed"),
					RoomList(l.holding), l.portals, std::string_view(l.verdict).starts_with("kept") ? std::to_string(l.slot) : std::string(),
					l.maskIndex == 0xFF ? std::string() : std::to_string(l.maskIndex), flags.empty() ? std::string() : flags.substr(1));
			}
			if (a_r.lightsDropped)
				fmt::format_to(it, "# {} more rows left out\n", a_r.lightsDropped);
			return out;
		}

		std::string PicksCsv(const Recording& a_r)
		{
			std::string out = "render_frame,scene_frame,source,light,kind,picked,drawn,mask,x,y,z,radius,fade,slices,reason\n";
			auto it = std::back_inserter(out);
			for (const auto& frame : a_r.picks)
				for (const auto& p : frame.picks)
					fmt::format_to(it, "{},{},{},{},{},{},{},{},{:.0f},{:.0f},{:.0f},{:.0f},{:.2f},{},{}\n", frame.renderFrame, frame.sceneFrame, frame.source, p.light, p.kind,
						p.picked ? 1 : 0, p.drawn ? 1 : 0, p.maskIndex == 0xFF ? std::string() : std::to_string(p.maskIndex), p.position[0], p.position[1], p.position[2],
						p.radius, p.fade, Csv(p.slices), Csv(p.reason));
			return out;
		}

		std::string LocalShadowsCsv(const Recording& a_r)
		{
			std::string out =
				"render_frame,cache_frame,inputs_snapshot,light,type,outcome,claims,target,engine_slice,cache_slice,map_radius,lookup_radius,"
				"tracked_radius,depth_bias,lookup_error,tracked_error,flags\n";
			auto it = std::back_inserter(out);
			// The depth error at the light's radius when a lookup divides by a_radius instead of the map's, in bias units: past 1 the
			// lookup shadows the surface itself (a smaller radius) or loses the shadow (a larger one) before the radius is reached.
			const auto error = [](const LocalShadowRow& a_row, float a_radius) {
				if (a_row.mapRadius <= 0.0f || a_radius <= 0.0f || a_row.depthBias <= 0.0f)
					return 0.0f;
				return std::abs(a_row.mapRadius / a_radius - 1.0f) / a_row.depthBias;
			};
			for (const auto& frame : a_r.localShadows)
				for (const auto& row : frame.rows) {
					const float lookup = error(row, row.lookupRadius);
					const float tracked = error(row, row.trackedRadius);
					std::string flags;
					if (lookup > 1.0f)
						flags += "LOOKUP-DIFFERS ";
					if (tracked > 1.0f)
						flags += "TRACKED-DIFFERS ";
					if (row.claims > 1)
						flags += "SLICE-SHARED ";
					if (!flags.empty())
						flags.pop_back();
					fmt::format_to(it, "{},{},{},{},{},{},{},{},{},{},{:.2f},{:.2f},{:.2f},{:.6f},{:.2f},{:.2f},{}\n", frame.renderFrame, frame.cacheFrame, frame.inputs,
						row.light, row.type, Csv(row.outcome), row.claims, row.target, row.engineSlice == ~0u ? std::string() : std::to_string(row.engineSlice),
						row.cacheSlice, row.mapRadius, row.lookupRadius, row.trackedRadius, row.depthBias, lookup, tracked, flags);
				}
			return out;
		}

		std::string GraphText(const Recording& a_r)
		{
			std::string out = fmt::format("DCLF capture {}: the portal graph at the window's first walk and at each change in it, read by the walk's thread.\n", a_r.capture);
			if (a_r.graphs.empty())
				out += "No walk in the window.\n";
			for (const auto& graph : a_r.graphs)
				out += '\n' + graph;
			if (a_r.graphsDropped)
				out += fmt::format("\n[... {} more graph descriptions left out]\n", a_r.graphsDropped);
			out += "\n[room bound changes in the window: a room's world bound against its last description's]\n";
			if (a_r.boundChanges.empty())
				out += "none\n";
			for (const auto& line : a_r.boundChanges)
				out += line + '\n';
			if (a_r.boundChangesDropped)
				out += fmt::format("... {} more\n", a_r.boundChangesDropped);
			out += "\n[the session's graph timeline: the last events, kept whether or not a capture records]\n";
			for (const auto& line : a_r.timeline)
				out += line + '\n';
			return out;
		}

		std::string StrictText(const Recording& a_r)
		{
			std::string out = fmt::format(
				"DCLF capture {}: the portal-strict lights (BSLight +0x47) of the scene node's active lights, at the window's first selection and at each change\n"
				"of their engine rooms (+0xD8). Light Limit Fix lights a strict light only in its engine rooms and its portals' shared nodes, so a light whose\n"
				"engine rooms do not hold it (NOT-HOLDING) lights nothing it should. holding: the graph's rooms whose multibound holds its position.\n",
				a_r.capture);
			for (const auto& line : a_r.strict)
				out += line + '\n';
			return out;
		}

		constexpr std::string_view kReadme =
			"The DCLF capture's portal history (Features/Portals/Diagnostics/PortalHistory.h). Every file covers the capture's window, a row per\n"
			"frame, so a problem that depends on the view angle reads from the frames it happened in. portals.txt, beside this folder, has one\n"
			"full portal dump (the walk's portals, occluders, programs and every root's room) at the window's first walk.\n"
			"Rooms are the graph's room indices (graph.txt), -1 for unbound space or a room not in the graph's list. A scene frame is the game\n"
			"update's step, a render frame frames.csv's; a context's generation joins a walk to the render frames that drew with it.\n"
			"\n"
			"walks.csv         every main camera walk: the game camera, the rooms its walk reached, its program words.\n"
			"views.csv         every render frame: the drawn camera against its context's walk (look_past_walk_deg, eye_offset), whether its\n"
			"                  programs came from the walk at the drawn camera (drawn_walk) with its rooms and time, and the dump's roots in the\n"
			"                  drawn view by their programs' answer, and where the game walk's words answer otherwise.\n"
			"roots.txt         the roots culled by view planes while in the drawn view, the roots that flipped between visible and culled while\n"
			"                  in it, the replay's disagreements between the game camera's walk and the drawn camera's, with the frames and the\n"
			"                  reason, and the totals per room.\n"
			"graph.txt         the graph's rooms (bound, multibound, cull mode, portals, occluders, lights, children outside the bound),\n"
			"                  portals with their rooms and shared nodes, DCLF's indexes against the graph's lists, bound changes in the\n"
			"                  window, and the session's timeline (when the graph, its rooms and portals, and each shadow light came).\n"
			"lights.csv        every shadow light candidate of every selection (native: its game half): verdict and why, DCLF's walk, the\n"
			"                  engine's rooms before and after native placed it again, the rooms holding it, slot and mask index. flags:\n"
			"                  ENGINE-DIFFERS the engine's rooms at the selection are not the walk's; STALE a kept light keeps rooms that\n"
			"                  are not the walk's after the frame's placement; PLACE-DIFFERS the placement's are not the walk's; NOT-HOLDING\n"
			"                  no engine room holds the light.\n"
			"strict-lights.txt every portal-strict light (Light Limit Fix's strict flag) when its engine rooms change, with the holding rooms.\n"
			"shadow-picks.csv  the render side's shadow lights per render frame: candidates, which were picked and why, mask and slices, and\n"
			"                  whether DCLF drew their maps.\n"
			"local-shadows.csv Light Limit Fix's local shadow cache per frame: every light it looked at, whether it copied the light's map and\n"
			"                  why not, the engine and cache slices, and the radii a lookup depends on. A paraboloid map stores distance /\n"
			"                  radius, so a lookup must divide by the radius the map was drawn with (map_radius); lookup_radius is what\n"
			"                  the cache's data holds, tracked_radius the caster tracking's. The errors are the depth error at the light's\n"
			"                  radius, in units of the lookup's bias. flags: LOOKUP-DIFFERS the lookup's radius is not the map's by more\n"
			"                  than the bias (shadows that flicker with the light's radius: whole surfaces dark past a sphere, or shadows\n"
			"                  gone); TRACKED-DIFFERS the tracking's radius is not the map's, so its inputs and the light set come from\n"
			"                  different moments; SLICE-SHARED more than one caster named the engine slice, and none was copied.\n";
	}

	void Begin(std::uint32_t a_capture)
	{
		auto recording = std::make_shared<Recording>();
		recording->capture = a_capture;
		recording->walks.reserve(1024);
		recording->views.reserve(1024);
		{
			std::lock_guard lock(mutex);
			current = std::move(recording);
		}
		Detail::window.store(a_capture, std::memory_order_relaxed);
		Detail::recording.store(true, std::memory_order_release);
	}

	void End()
	{
		Detail::recording.store(false, std::memory_order_release);
	}

	std::shared_ptr<Recording> Take()
	{
		Detail::recording.store(false, std::memory_order_release);
		std::shared_ptr<Recording> taken;
		{
			std::lock_guard lock(mutex);
			taken = std::exchange(current, nullptr);
		}
		if (!taken)
			return nullptr;
		std::lock_guard lock(timelineMutex);
		taken->timeline.assign(timeline.begin(), timeline.end());
		if (timelineTotal > timeline.size())
			taken->timeline.insert(taken->timeline.begin(), fmt::format("({} earlier events not kept)", timelineTotal - timeline.size()));
		return taken;
	}

	void Cancel()
	{
		Detail::recording.store(false, std::memory_order_release);
		std::lock_guard lock(mutex);
		current.reset();
	}

	std::vector<std::pair<std::string, std::string>> Files(Recording& a_r)
	{
		std::vector<ViewCounts> counts;
		std::vector<RootTrack> tracks;
		EvaluateRoots(a_r, counts, tracks);
		std::vector<std::pair<std::string, std::string>> files;
		files.emplace_back("README.txt", std::string(kReadme) +
											 (a_r.dropped || a_r.contextsDropped ? fmt::format("\nThis capture left out {} rows past {} frames, and held no context for {} walks "
																							   "past {} program words.\n",
																					   a_r.dropped, kMaxFrames, a_r.contextsDropped, kMaxContextWords) :
																				   std::string()));
		files.emplace_back("walks.csv", WalksCsv(a_r));
		files.emplace_back("views.csv", ViewsCsv(a_r, counts));
		files.emplace_back("roots.txt", RootsText(a_r, counts, tracks));
		files.emplace_back("graph.txt", GraphText(a_r));
		files.emplace_back("lights.csv", LightsCsv(a_r));
		files.emplace_back("strict-lights.txt", StrictText(a_r));
		files.emplace_back("shadow-picks.csv", PicksCsv(a_r));
		files.emplace_back("local-shadows.csv", LocalShadowsCsv(a_r));
		// The contexts are not needed past this.
		a_r.contexts.clear();
		return files;
	}

	void NoteWalk(WalkRow a_row, ::DCLF::Portals::ContextHold a_context)
	{
		WithRecording([&](Recording& a_r) {
			if (a_r.walks.size() >= kMaxFrames) {
				++a_r.dropped;
				return;
			}
			if (a_context && !a_r.contexts.contains(a_row.generation)) {
				if (a_r.contextWords + a_context->programs.size() <= kMaxContextWords) {
					a_r.contextWords += a_context->programs.size();
					a_r.contexts.emplace(a_row.generation, std::move(a_context));
				} else
					++a_r.contextsDropped;
			}
			a_r.walks.push_back(std::move(a_row));
		});
	}

	void NoteGraph(std::string a_text)
	{
		WithRecording([&](Recording& a_r) {
			if (a_r.graphs.size() < kMaxGraphs)
				a_r.graphs.push_back(std::move(a_text));
			else
				++a_r.graphsDropped;
		});
	}

	void NoteBoundChange(std::string a_line)
	{
		WithRecording([&](Recording& a_r) {
			if (a_r.boundChanges.size() < kMaxLines)
				a_r.boundChanges.push_back(std::move(a_line));
			else
				++a_r.boundChangesDropped;
		});
	}

	void NoteTimeline(std::uint32_t a_sceneFrame, std::string a_line)
	{
		const auto now = std::chrono::steady_clock::now();
		std::lock_guard lock(timelineMutex);
		if (timelineTotal++ == 0)
			timelineStart = now;
		timeline.push_back(fmt::format("+{:.3f} s, scene frame {}: {}", std::chrono::duration<double>(now - timelineStart).count(), a_sceneFrame, a_line));
		if (timeline.size() > kTimeline)
			timeline.pop_front();
	}

	void NoteRoots(std::vector<RootRecord> a_roots, const void* a_rooms, const void* a_shared, std::uint64_t a_generation)
	{
		WithRecording([&](Recording& a_r) {
			if (a_r.rootsSet)
				return;
			a_r.rootsSet = true;
			a_r.roots = std::move(a_roots);
			a_r.rootRooms = a_rooms;
			a_r.rootShared = a_shared;
			a_r.rootGeneration = a_generation;
		});
	}

	void NoteView(const ViewRow& a_row)
	{
		WithRecording([&](Recording& a_r) {
			if (a_r.views.size() < kMaxFrames)
				a_r.views.push_back(a_row);
			else
				++a_r.dropped;
		});
	}

	void NoteShadowPicks(std::uint64_t a_renderFrame, std::uint32_t a_sceneFrame, std::string_view a_source, std::span<const ShadowPick> a_picks)
	{
		WithRecording([&](Recording& a_r) {
			if (a_r.picks.size() >= kMaxFrames) {
				++a_r.dropped;
				return;
			}
			a_r.picks.push_back({ a_renderFrame, a_sceneFrame, std::string(a_source), { a_picks.begin(), a_picks.end() } });
		});
	}

	void NoteLocalShadows(std::uint64_t a_renderFrame, std::uint32_t a_cacheFrame, std::uint64_t a_inputs, std::span<const LocalShadowRow> a_rows)
	{
		WithRecording([&](Recording& a_r) {
			if (a_r.localShadows.size() >= kMaxFrames) {
				++a_r.dropped;
				return;
			}
			a_r.localShadows.push_back({ a_renderFrame, a_cacheFrame, a_inputs, { a_rows.begin(), a_rows.end() } });
		});
	}

	void NoteSelection(std::vector<LightRow> a_rows)
	{
		WithRecording([&](Recording& a_r) {
			for (auto& row : a_rows) {
				if (a_r.lights.size() >= kMaxLightRows) {
					++a_r.lightsDropped;
					continue;
				}
				a_r.lights.push_back(std::move(row));
			}
		});
	}

	void NotePlaced(const void* a_light, std::vector<std::int32_t> a_rooms)
	{
		WithRecording([&](Recording& a_r) {
			// The newest selection's row for the light.
			if (a_r.lights.empty())
				return;
			const auto selection = a_r.lights.back().selection;
			const auto frame = a_r.lights.back().sceneFrame;
			for (auto it = a_r.lights.rbegin(); it != a_r.lights.rend() && it->selection == selection && it->sceneFrame == frame; ++it)
				if (it->light == a_light) {
					it->placed = std::move(a_rooms);
					it->placedSet = true;
					return;
				}
		});
	}

	bool StrictLightChanged(const void* a_light, const std::vector<std::int32_t>& a_engine)
	{
		std::lock_guard lock(mutex);
		if (!current)
			return false;
		const auto it = current->strictLast.find(a_light);
		return it == current->strictLast.end() || it->second != a_engine;
	}

	void NoteStrictLight(const void* a_light, std::uint32_t a_sceneFrame, std::vector<std::int32_t> a_engine, std::string a_line)
	{
		WithRecording([&](Recording& a_r) {
			auto [it, added] = a_r.strictLast.try_emplace(a_light);
			if (!added && it->second == a_engine)
				return;
			it->second = std::move(a_engine);
			if (a_r.strict.size() < kMaxLines)
				a_r.strict.push_back(fmt::format("scene frame {}{}: {}", a_sceneFrame, added ? "" : " (changed)", a_line));
		});
	}
}
