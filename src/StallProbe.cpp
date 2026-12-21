#include "StallProbe.h"

#if !defined(CS_RELEASE_PROFILE)

#include "PoseWatch.h"
#include "EnginePorts/Engine.h"
#include "RenderGraph/Native/Native.h"
#include "Utils/CameraAngles.h"
#include "Utils/Switches.h"
#include "Simulation/Lane/Physics.h"
#include "Snapshot/Publication.h"
#include "Testing/Testing.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <Render/RenderGraph/RecordFrameStats.h>

#include <intrin.h>

namespace StallProbe
{
	using Util::CameraAngles::Elevation;
	using Util::CameraAngles::Heading;

	namespace
	{
		constexpr auto kParts = static_cast<std::size_t>(CsPart::kCount);
		constexpr const char* kPartNames[kParts] = { "cs.capture", "cs.game_frame", "cs.pace_wait", "cs.main_tick" };
		constexpr auto kRenderParts = static_cast<std::size_t>(RenderPart::kCount);
		constexpr const char* kRenderPartNames[kRenderParts] = { "park", "reflex", "adopt", "begin", "record", "pace", "interface", "end" };
		constexpr auto kRenderMarks = static_cast<std::size_t>(RenderMark::kCount);
		constexpr const char* kRenderMarkNames[kRenderMarks] = { "adopted", "camera", "recorded" };
		// About nine minutes of updates at 60 per second, and of renders at 240 per second.
		constexpr std::size_t kUpdateRecords = 1 << 15;
		constexpr std::size_t kRenderRecords = 1 << 17;
		// A gap at least this long between two updates' starts is logged as it happens.
		constexpr std::int64_t kLiveLogNs = 100'000'000;

		struct UpdateRecord
		{
			std::int64_t endNs = 0;
			std::uint32_t durUs = 0;
			std::uint32_t loadEpoch = 0;
			std::uint8_t kind = 0;
			bool paused = false;
			bool interior = false;
			float x = 0.0f, y = 0.0f;
			std::array<std::uint32_t, kParts> partUs{};
			std::array<std::uint32_t, kMaxSlots> siteUs{};
			std::array<std::uint16_t, kMaxSlots> siteCalls{};
			std::string slow;  // CS's steps of 4 ms or more (SlowScope)
			std::string mark;  // the test marks given since the last update
		};

		struct RenderRecord
		{
			std::int64_t presentNs = 0;
			std::int64_t publishedNs = 0;
			std::uint64_t snapshot = 0;
			std::array<std::uint32_t, kRenderParts> partUs{};
			// The latency chain: the render's marks, the newest published snapshot at its camera and at its Present, and the drawn
			// snapshot's chain (its poll, Main::UpdatePlayer, capture, camera angles). steady_clock ns; 0 when unknown.
			std::array<std::int64_t, kRenderMarks> markNs{};
			std::int64_t newestAtCameraNs = 0, newestAtPresentNs = 0;
			std::int64_t pollNs = 0, updatePlayerStartNs = 0, updatePlayerEndNs = 0, captureNs = 0;
			RE::NiMatrix3 rotation{};
			// The camera the render drew: the snapshot's, or late look's turn of it (Camera Latency Fix).
			RE::NiMatrix3 drawnRotation{};
			// The presentation measurement: the drawn eye, the clock's blend factors (NaN: none),
			// and the frame values upload whose watched rows the report joins in.
			RE::NiPoint3 drawnEye{};
			bool haveEye = false;
			float alphaMain = std::numeric_limits<float>::quiet_NaN(), alphaLane = std::numeric_limits<float>::quiet_NaN();
			std::uint64_t valuesSeq = 0;
			std::int64_t queuedPresentNs = 0;
			// The watched actors' lights and grass bodies (OnDrawnPoint), by WatchedPoint.
			std::array<RE::NiPoint3, static_cast<std::size_t>(WatchedPoint::kCount)> points{};
			std::uint32_t havePoints = 0;
			RelocationCommit relocations{};
			// The running time of the thread that renders and of the submission thread since the last record, in cycles.
			std::int64_t renderCycles = 0, submitCycles = 0;
			// ORG's inline late batch recording since the last record, the stage schedule switches, and the revision recordings.
			org::diagnostics::RecordFrameCounts recording;
			std::uint32_t stageSwitches = 0;
		};
		constexpr const char* kPointNames[static_cast<std::size_t>(WatchedPoint::kCount)] = { "plight", "plight0", "nlight", "nlight0", "pgrass",
			"pgrass0", "ngrass", "ngrass0", "pivot", "pivot0", "eye0" };

		constexpr auto kWatched = static_cast<std::size_t>(WatchedRow::kCount);
		/** @brief One upload job's watched rows, by its sequence in a ring. Written by the job, read by the report. */
		struct DrawnRows
		{
			std::atomic<std::uint64_t> seq{ 0 };
			std::array<RE::NiPoint3, kWatched> at{};
			std::array<float, kWatched> heading{}, newestHeading{};
			std::array<bool, kWatched> have{};
		};
		constexpr std::size_t kDrawnRows = 1 << 17;
		constexpr std::size_t kValuesJobs = 1 << 17;
		constexpr const char* kValuesStepNames[static_cast<std::size_t>(ValuesStep::kCount)] = { "turn", "open", "apply", "still", "blend-rows", "blend", "billboards", "held",
			"probe", "live", "forward", "spheres", "pools", "late", "gather", "write", "publish" };

		/** @brief One game update's latency chain, by snapshot id in a ring. Written on the game thread, read at Present. */
		struct Chain
		{
			std::atomic<std::uint64_t> id{ 0 };
			std::int64_t pollNs = 0, updatePlayerStartNs = 0, updatePlayerEndNs = 0, captureNs = 0;
			RE::NiMatrix3 rotation{};
		};
		constexpr std::size_t kChains = 1024;

		/** @brief One look hop (LookHop): when, on which thread, the player's yaw then and the hop's value. */
		struct Hop
		{
			std::int64_t ns = 0;
			std::uint32_t thread = 0;
			LookHop hop = LookHop::kCount;
			float yaw = 0.0f, value = 0.0f, value2 = 0.0f, camera = 0.0f, target = 0.0f, node = 0.0f;
			std::uint64_t id = 0;
			// The movement table: data.location, the third-person root, its root bone, the character controller, the world camera.
			RE::NiPoint3 location, root, bone, controller, cameraAt;
			float pitch = 0.0f, cameraPitch = 0.0f;  // the player's data.angle.x and the world camera's elevation
		};
		// About nine minutes at 60 updates a second with ten hops an update.
		constexpr std::size_t kHops = 1 << 19;
		// The copy group's parts: about twenty an update, so about three minutes at 300 updates a second.
		constexpr std::size_t kGroupParts = 1 << 20;
		struct GroupPartRecord
		{
			std::int64_t beginNs = 0, endNs = 0, cycles = -1;
			std::uint64_t id = 0;
			const char* name = nullptr;
			std::uint32_t thread = 0, value = 0, value2 = 0;
			GroupPart part = GroupPart::kCount;
		};
		constexpr const char* kGroupPartNames[static_cast<std::size_t>(GroupPart::kCount)] = { "open", "barrier", "start", "seal", "end", "member", "kick",
			"sample_job", "sample_turn", "sample_begin", "sample_list", "sample_root_views", "sample_items", "sample_items_work", "sample_roots",
			"sample_mark", "sample_shading", "sample_registered", "sample_palettes", "kick_step" };
		constexpr const char* kHopNames[static_cast<std::size_t>(LookHop::kCount)] = { "poll", "agent_in", "agent_out", "delta_in",
			"delta_out", "player_in", "player_out", "camera_state", "capture", "camera_out", "sample_in", "sample_out", "draw_in", "draw_out",
			"update_end", "job_end", "player_moved", "stage", "barrier", "group_in", "group_out" };
		constexpr const char* kUpdatePlayerSite = "Main::UpdatePlayer (in Main::Update)";

		struct State
		{
			std::array<std::atomic<std::int64_t>, kMaxSlots> siteTicks{};
			std::array<std::atomic<std::uint32_t>, kMaxSlots> siteThread{};
			std::array<std::atomic<std::uint32_t>, kMaxSlots> siteCalls{};
			std::array<bool, kMaxSlots> siteCounted{};
			std::array<bool, kMaxSlots> siteJob{};  // a serving-thread frame job's slot
			std::array<const char*, kMaxSlots> siteNames{};
			std::array<std::int64_t, kParts> partTicks{};  // game thread
			std::string slow;							  // game thread: this update's SlowScope steps of 4 ms or more
			std::mutex markMutex;
			std::string mark;  // under markMutex
			std::unique_ptr<UpdateRecord[]> updates = std::make_unique<UpdateRecord[]>(kUpdateRecords);
			std::size_t updateCount = 0;  // main thread
			std::unique_ptr<RenderRecord[]> renders = std::make_unique<RenderRecord[]>(kRenderRecords);
			std::atomic<std::size_t> renderCount{ 0 };
			std::uint32_t mainThread = 0;
			std::int64_t lastStartNs = 0;
			std::uint32_t loadEpoch = 0;  // one more for each update that ends with the loading menu open
			// The latency chain. The poll is any thread's; the rest the game thread's.
			std::atomic<std::int64_t> lastPollNs{ 0 };
			std::uint32_t updatePlayerSlot = kMaxSlots;
			std::int64_t updatePlayerPollNs = 0, updatePlayerStartNs = 0, updatePlayerEndNs = 0;  // game thread: the latest call
			std::unique_ptr<Chain[]> chains = std::make_unique<Chain[]>(kChains);
			std::atomic<std::int64_t> newestNs{ 0 };
			std::atomic<std::uint32_t> stageSwitches{ 0 };  // OnStageSwitch, since the last render record
			std::mutex lookMutex;
			std::vector<std::tuple<std::int64_t, std::int32_t, std::int32_t>> looks;  // under lookMutex: the look steps' poll times and counts (x, y)
			std::unique_ptr<Hop[]> hops = std::make_unique<Hop[]>(kHops);
			std::atomic<std::size_t> hopCount{ 0 };
			std::unique_ptr<GroupPartRecord[]> groupParts = std::make_unique<GroupPartRecord[]>(kGroupParts);
			std::atomic<std::size_t> groupPartCount{ 0 };
			// The cycle counter against the steady clock at the start, so the report can turn thread cycles into time.
			std::int64_t startNs = 0;
			std::uint64_t startTsc = 0;
			// The player's root bone, found on the main thread; every one found is held to the end, so any thread may read it.
			std::atomic<RE::NiAVObject*> bone{ nullptr };
			const RE::NiAVObject* boneRoot = nullptr;              // main thread
			std::vector<RE::NiPointer<RE::NiAVObject>> bonesHeld;  // main thread
			// The watched bodies: the NPC's form id, and per body the geometry (a key), its bone rows and its palette block (offset in the
			// high half, rows in the low half; 0 for none). The geometry and rows are under watchMutex.
			std::atomic<std::uint32_t> watchedNpc{ 0 };
			std::mutex watchMutex;
			std::array<const void*, kWatched> watchedGeometry{};
			std::array<std::uint32_t, kWatched> watchedRows{};
			std::array<std::atomic<std::uint64_t>, kWatched> watchedBlock{};
			std::array<std::int64_t, kWatched> watchedSeenNs{};  // the watched geometry's last sample, steady ns
			// Every palette block of the player's skins, by offset: rows and the last sample, steady ns. Under watchMutex.
			std::map<std::uint32_t, std::pair<std::uint32_t, std::int64_t>> playerBlocks;
			// The player's and the watched NPC's skin HDT-SMP moved (OnPhysicsSkin), keys; under watchMutex.
			std::array<const void*, 2> physicsSkin{};
			// The watched texture transform's draws (OnTextureWatch), in upload order.
			std::mutex textureMutex;
			std::vector<TextureWatch> textures;
			std::unique_ptr<DrawnRows[]> drawnRows = std::make_unique<DrawnRows[]>(kDrawnRows);
			std::unique_ptr<ValuesJob[]> valuesJobs = std::make_unique<ValuesJob[]>(kValuesJobs);
			std::atomic<std::size_t> valuesJobCount{ 0 };
			std::array<std::atomic<const char*>, kValuesPools> valuesPoolNames{};
		};

		State* g_state = nullptr;
		// The render parts of the thread that renders: the time since the last Present, and each open part's start.
		thread_local std::array<std::int64_t, kRenderParts> t_renderTicks{};
		thread_local std::array<std::int64_t, kRenderParts> t_renderOpen{};
		thread_local std::array<std::int64_t, kRenderMarks> t_renderMarks{};
		thread_local std::int64_t t_newestAtCamera = 0;
		thread_local RE::NiMatrix3 t_drawnRotation{};
		thread_local RE::NiPoint3 t_drawnEye{};
		thread_local bool t_haveEye = false;
		thread_local float t_alphaMain = std::numeric_limits<float>::quiet_NaN(), t_alphaLane = std::numeric_limits<float>::quiet_NaN();
		thread_local std::uint64_t t_valuesSeq = 0;
		thread_local std::int64_t t_queuedPresentNs = 0;
		thread_local std::array<RE::NiPoint3, static_cast<std::size_t>(WatchedPoint::kCount)> t_points{};
		thread_local std::uint32_t t_havePoints = 0;
		thread_local RelocationCommit t_relocations{};
		thread_local std::uint64_t t_renderCycles = 0, t_submitCycles = 0;
		std::atomic<HANDLE> g_submitThread{ nullptr };  // kept open to the exit

		std::int64_t CyclesSince(HANDLE a_thread, std::uint64_t& a_last)
		{
			ULONG64 cycles = 0;
			if (!a_thread || !::QueryThreadCycleTime(a_thread, &cycles))
				return 0;
			const auto last = std::exchange(a_last, cycles);
			return last ? static_cast<std::int64_t>(cycles - last) : 0;
		}

		std::int64_t SteadyNs() noexcept
		{
			return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		std::int64_t Frequency() noexcept
		{
			static const std::int64_t frequency = [] {
				LARGE_INTEGER f{};
				::QueryPerformanceFrequency(&f);
				return f.QuadPart;
			}();
			return frequency;
		}

		/** @brief QPC ticks to nanoseconds, as MSVC's steady_clock counts them, so the two clocks compare. */
		std::int64_t ToNs(std::int64_t a_ticks) noexcept
		{
			const auto f = Frequency();
			return (a_ticks / f) * 1'000'000'000 + (a_ticks % f) * 1'000'000'000 / f;
		}

		std::uint32_t ToUs(std::int64_t a_ticks) noexcept
		{
			return static_cast<std::uint32_t>(std::clamp<std::int64_t>(ToNs(a_ticks) / 1000, 0, UINT32_MAX));
		}

		/** @brief The nearest-rank percentile of sorted values. */
		double Percentile(const std::vector<double>& a_sorted, double a_p)
		{
			if (a_sorted.empty())
				return 0.0;
			const auto rank = static_cast<std::size_t>(std::ceil(a_p * static_cast<double>(a_sorted.size())));
			return a_sorted[std::clamp<std::size_t>(rank, 1, a_sorted.size()) - 1];
		}

		nlohmann::json GapSummary(std::vector<double> a_gaps, std::string& a_line)
		{
			std::sort(a_gaps.begin(), a_gaps.end());
			const auto over = [&a_gaps](double a_ms) { return static_cast<std::size_t>(a_gaps.end() - std::upper_bound(a_gaps.begin(), a_gaps.end(), a_ms)); };
			const double maxMs = a_gaps.empty() ? 0.0 : a_gaps.back();
			a_line = fmt::format("{} gaps, p50 {:.1f} ms, p99 {:.1f}, p99.9 {:.1f}, max {:.1f}; over 50 ms {}, over 100 {}, over 250 {}", a_gaps.size(),
				Percentile(a_gaps, 0.5), Percentile(a_gaps, 0.99), Percentile(a_gaps, 0.999), maxMs, over(50), over(100), over(250));
			return { { "count", a_gaps.size() }, { "p50", Percentile(a_gaps, 0.5) }, { "p99", Percentile(a_gaps, 0.99) }, { "p999", Percentile(a_gaps, 0.999) },
				{ "max", maxMs }, { "over50", over(50) }, { "over100", over(100) }, { "over250", over(250) } };
		}

		/** @brief Writes both tables and the summary. At exit, on the exit step's thread; the threads that record may still run. */
		void Report()
		{
			auto& s = *g_state;
			auto directory = Testing::RunDirectory();
			if (directory.empty())
				directory = logger::log_directory().value_or(std::filesystem::path{});
			std::uint32_t slots = 0;
			while (slots < kMaxSlots && s.siteNames[slots])
				++slots;
			const auto updates = s.updateCount;
			const auto renders = std::min(s.renderCount.load(std::memory_order_acquire), kRenderRecords);
			{
				std::ofstream out(directory / "stall-updates.csv");
				out << "end_ns,dur_us,load_epoch,kind,paused,interior,x,y";
				for (const auto* name : kPartNames)
					out << ',' << name;
				for (std::uint32_t k = 0; k < slots; ++k)
					out << ",\"" << s.siteNames[k] << '"';
				for (std::uint32_t k = 0; k < slots; ++k)
					if (s.siteCounted[k])
						out << ",\"#" << s.siteNames[k] << '"';
				out << ",cs_slow,mark\n";
				for (std::size_t i = 0; i < updates; ++i) {
					const auto& r = s.updates[i];
					out << r.endNs << ',' << r.durUs << ',' << r.loadEpoch << ',' << int(r.kind) << ',' << int(r.paused) << ',' << int(r.interior) << ','
						<< r.x << ',' << r.y;
					for (const auto us : r.partUs)
						out << ',' << us;
					for (std::uint32_t k = 0; k < slots; ++k)
						out << ',' << r.siteUs[k];
					for (std::uint32_t k = 0; k < slots; ++k)
						if (s.siteCounted[k])
							out << ',' << r.siteCalls[k];
					out << ",\"" << r.slow << "\",\"" << r.mark << "\"\n";
				}
			}
			{
				std::ofstream out(directory / "stall-renders.csv");
				out << "present_ns,published_ns,snapshot";
				for (const auto* name : kRenderPartNames)
					out << ",r." << name;
				for (const auto* name : kRenderMarkNames)
					out << ",m." << name;
				out << ",newest_camera_ns,newest_present_ns,poll_ns,up_start_ns,up_end_ns,capture_ns,yaw,pitch,drawn_yaw,drawn_pitch";
				// The presentation measurement: blank where a render has no value (no blend yet, no watched row, no upload).
				out << ",values_seq,alpha_main,alpha_lane,cam_x,cam_y,cam_z,player_x,player_y,player_z,npc_x,npc_y,npc_z,phys_x,phys_y,phys_z,nphys_x,nphys_y,nphys_z";
				for (const auto* name : kPointNames)
					out << ',' << name << "_x," << name << "_y," << name << "_z";
				// The watched bodies' headings in radians, drawn and in their newest blend sample.
				out << ",player_heading,player_heading_newest,npc_heading,npc_heading_newest,phys_heading,phys_heading_newest,nphys_heading,nphys_heading_newest";
				out << ",render_cpu_us,submit_cpu_us,reloc.seal,reloc.commit,reloc.poll,reloc.wait,reloc.queue,reloc.switch,reloc.submit,reloc.queued,reloc.switched,reloc.waits";
				// The whole rotations, which have no singular heading at the vertical: the cameras' forward and right axes.
				for (const auto* name : { "snap", "drawn" })
					out << ',' << name << "_fx," << name << "_fy," << name << "_fz," << name << "_rx," << name << "_ry," << name << "_rz";
				// Inline late batch recording (org::diagnostics::RecordFrameStats): resolved, kept, recorded and recording us by thread
				// kind, passes recorded, misses by reason, ticket reprepares and waits, the committing thread's RecordLate, revision
				// recordings, stage switches. The longest batch recording is last (heaviest).
				out << ",rec.resolved,rec.kept";
				for (const auto* name : org::diagnostics::kRecordThreadNames)
					out << ",rec.n." << name;
				for (const auto* name : org::diagnostics::kRecordThreadNames)
					out << ",rec.us." << name;
				out << ",rec.passes";
				for (const auto* name : org::diagnostics::kRecordMissNames)
					out << ",miss." << name;
				out << ",rec.reprepares,rec.reprepare_us,rec.ticket_waits,rec.ticket_wait_us,rec.record_late_us,rec.revision,rec.stage_switches,rec.heaviest,queued_present_ns";
				out << '\n';
				const double usPerCycle = static_cast<double>(SteadyNs() - s.startNs) / 1e3 / static_cast<double>(std::max<std::uint64_t>(1, __rdtsc() - s.startTsc));
				const auto point = [&out](bool a_have, const RE::NiPoint3& a_at) {
					if (a_have)
						out << ',' << a_at.x << ',' << a_at.y << ',' << a_at.z;
					else
						out << ",,,";
				};
				for (std::size_t i = 0; i < renders; ++i) {
					const auto& r = s.renders[i];
					out << r.presentNs << ',' << r.publishedNs << ',' << r.snapshot;
					for (const auto us : r.partUs)
						out << ',' << us;
					for (const auto ns : r.markNs)
						out << ',' << ns;
					out << ',' << r.newestAtCameraNs << ',' << r.newestAtPresentNs << ',' << r.pollNs << ',' << r.updatePlayerStartNs << ','
						<< r.updatePlayerEndNs << ',' << r.captureNs << ',' << Heading(r.rotation.entry) << ',' << Elevation(r.rotation.entry) << ','
						<< Heading(r.drawnRotation.entry) << ',' << Elevation(r.drawnRotation.entry) << ',' << r.valuesSeq << ',';
					if (!std::isnan(r.alphaMain))
						out << r.alphaMain;
					out << ',';
					if (!std::isnan(r.alphaLane))
						out << r.alphaLane;
					point(r.haveEye, r.drawnEye);
					// The upload job finished before the exit report; a later upload in the same ring entry leaves the row blank.
					const auto& rows = s.drawnRows[r.valuesSeq % kDrawnRows];
					const bool joined = r.valuesSeq && rows.seq.load(std::memory_order_acquire) == r.valuesSeq;
					for (std::size_t k = 0; k < kWatched; ++k)
						point(joined && rows.have[k], rows.at[k]);
					for (std::size_t k = 0; k < r.points.size(); ++k)
						point((r.havePoints >> k) & 1u, r.points[k]);
					for (std::size_t k = 0; k < kWatched; ++k) {
						const bool have = joined && rows.have[k];
						out << ',';
						if (have)
							out << rows.heading[k];
						out << ',';
						if (have)
							out << rows.newestHeading[k];
					}
					const auto& moves = r.relocations;
					out << ',' << static_cast<double>(r.renderCycles) * usPerCycle << ',' << static_cast<double>(r.submitCycles) * usPerCycle << ','
						<< moves.sealUs << ',' << moves.commitUs << ',' << moves.pollUs << ',' << moves.waitUs << ',' << moves.queueUs << ',' << moves.switchUs << ','
						<< moves.submitUs << ',' << moves.queued << ',' << moves.switched << ',' << moves.waits;
					for (const auto* rotation : { &r.rotation, &r.drawnRotation })
						for (const std::uint32_t column : { 0u, 2u })
							point(true, { rotation->entry[0][column], rotation->entry[1][column], rotation->entry[2][column] });
					const auto& rec = r.recording;
					out << ',' << rec.resolved << ',' << rec.kept;
					for (const auto n : rec.recorded)
						out << ',' << n;
					for (const auto us : rec.recordUs)
						out << ',' << us;
					out << ',' << rec.passes;
					for (const auto n : rec.misses)
						out << ',' << n;
					out << ',' << rec.reprepares << ',' << rec.reprepareUs << ',' << rec.ticketWaits << ',' << rec.ticketWaitUs << ',' << rec.recordLateUs << ','
						<< rec.revisionRecordings << ',' << r.stageSwitches << ",\"" << rec.heaviest << ' ' << rec.heaviestUs << "\"," << r.queuedPresentNs;
					out << '\n';
				}
			}
			{
				std::ofstream out(directory / "stall-hops.csv");
				out << "ns,thread,hop,yaw,value,value2,camera,target,node,id,loc_x,loc_y,loc_z,root_x,root_y,root_z,bone_x,bone_y,bone_z,cc_x,"
					   "cc_y,cc_z,cam_x,cam_y,cam_z\n";
				const auto hops = std::min(s.hopCount.load(std::memory_order_acquire), kHops);
				for (std::size_t i = 0; i < hops; ++i) {
					const auto& h = s.hops[i];
					out << h.ns << ',' << h.thread << ',' << kHopNames[static_cast<std::size_t>(h.hop)] << ',' << h.yaw << ',' << h.value << ',' << h.value2 << ',' << h.camera << ',' << h.target << ',' << h.node << ',' << h.id;
					for (const auto* p : { &h.location, &h.root, &h.bone, &h.controller, &h.cameraAt })
						out << ',' << p->x << ',' << p->y << ',' << p->z;
					out << '\n';
				}
			}
			{
				// QueryThreadCycleTime counts at the invariant TSC's rate on current CPUs.
				const double nsPerCycle = static_cast<double>(SteadyNs() - s.startNs) / static_cast<double>(std::max<std::uint64_t>(1, __rdtsc() - s.startTsc));
				std::ofstream out(directory / "stall-group.csv");
				out << "begin_ns,end_ns,cpu_ns,thread,part,id,value,value2,name\n";
				const auto parts = std::min(s.groupPartCount.load(std::memory_order_acquire), kGroupParts);
				for (std::size_t i = 0; i < parts; ++i) {
					const auto& r = s.groupParts[i];
					out << r.beginNs << ',' << r.endNs << ',' << (r.cycles < 0 ? -1 : static_cast<std::int64_t>(static_cast<double>(r.cycles) * nsPerCycle)) << ','
						<< r.thread << ',' << kGroupPartNames[static_cast<std::size_t>(r.part)] << ',' << r.id << ',' << r.value << ',' << r.value2 << ",\""
						<< (r.name ? r.name : "") << "\"\n";
				}
			}
			{
				const double nsPerCycle = static_cast<double>(SteadyNs() - s.startNs) / static_cast<double>(std::max<std::uint64_t>(1, __rdtsc() - s.startTsc));
				std::ofstream out(directory / "stall-values.csv");
				out << "seq,kick_ns,dispatch_ns,start_ns,end_ns,cpu_ns";
				for (const auto* name : kValuesStepNames)
					out << ",s." << name;
				for (std::size_t p = 0; p < kValuesPools; ++p) {
					const auto* name = s.valuesPoolNames[p].load(std::memory_order_acquire);
					out << ",p." << (name ? name : std::to_string(p).c_str());
				}
				out << ",tickets,staged_rows,staged_palette_rows,blend_rows,blend_blocks,blend_palette_rows,copied_kb,runs,sent_kb,cpu\n";
				const auto jobs = std::min(s.valuesJobCount.load(std::memory_order_acquire), kValuesJobs);
				for (std::size_t i = 0; i < jobs; ++i) {
					const auto& j = s.valuesJobs[i];
					out << j.seq << ',' << j.kickNs << ',' << j.dispatchNs << ',' << j.startNs << ',' << j.endNs << ','
						<< static_cast<std::int64_t>(static_cast<double>(j.cycles) * nsPerCycle);
					for (const auto ns : j.stepNs)
						out << ',' << ns;
					for (const auto ns : j.poolNs)
						out << ',' << ns;
					out << ',' << j.tickets << ',' << j.stagedRows << ',' << j.stagedPaletteRows << ',' << j.blendRows << ',' << j.blendBlocks << ',' << j.blendPaletteRows
						<< ',' << j.copiedKb << ',' << j.runs << ',' << j.sentKb << ',' << j.cpu << '\n';
				}
			}
			{
				std::ofstream out(directory / "stall-texture.csv");
				out << "ns,present,alpha,from_time,to_time,newest_time,u,v,newest_u,newest_v,blend,jump,key,jumps,lerps\n";
				std::scoped_lock lock(s.textureMutex);
				for (const auto& t : s.textures)
					out << t.ns << ',' << t.present << ',' << t.alpha << ',' << t.fromTime << ',' << t.toTime << ',' << t.newestTime << ',' << t.u << ',' << t.v << ','
						<< t.newestU << ',' << t.newestV << ',' << int(t.blend) << ',' << int(t.jump) << ',' << t.key << ',' << t.jumps << ',' << t.lerps << '\n';
			}
			{
				std::ofstream out(directory / "stall-looks.csv");
				out << "poll_ns,counts,counts_y\n";
				std::scoped_lock lock(s.lookMutex);
				for (const auto& [ns, counts, countsY] : s.looks)
					out << ns << ',' << counts << ',' << countsY << '\n';
			}
			// Gaps between update starts and between Presents, leaving out any that spans a load.
			std::vector<double> updateGaps, renderGaps;
			for (std::size_t i = 1; i < updates; ++i) {
				const auto& a = s.updates[i - 1];
				const auto& b = s.updates[i];
				if (a.loadEpoch == b.loadEpoch && !a.paused && !b.paused)
					updateGaps.push_back(static_cast<double>((b.endNs - b.durUs * 1000ll) - (a.endNs - a.durUs * 1000ll)) / 1e6);
			}
			for (std::size_t i = 1; i < renders; ++i)
				renderGaps.push_back(static_cast<double>(s.renders[i].presentNs - s.renders[i - 1].presentNs) / 1e6);
			std::string updateLine, renderLine;
			auto updateJson = GapSummary(std::move(updateGaps), updateLine);
			auto renderJson = GapSummary(std::move(renderGaps), renderLine);
			logger::info("[StallProbe] updates: {}", updateLine);
			logger::info("[StallProbe] renders: {}", renderLine);
			for (std::uint32_t k = 0; k < slots; ++k) {
				const auto thread = s.siteThread[k].load(std::memory_order_relaxed);
				logger::info("[StallProbe] site {}: {} ({})", k, s.siteNames[k], !thread ? "never ran" : thread == s.mainThread ? "main thread" : fmt::format("thread {}", thread));
			}
			logger::info("[StallProbe] wrote {} updates and {} renders to {}", updates, renders, directory.string());
			Testing::SetReport("stall", { { "updates", std::move(updateJson) }, { "renders", std::move(renderJson) } });
		}

		/** @brief Logs one long gap with its update's biggest parts. */
		void LogGap(const UpdateRecord& a_record, double a_gapMs)
		{
			auto& s = *g_state;
			std::vector<std::pair<std::uint32_t, const char*>> parts;
			for (std::size_t p = 0; p < kParts; ++p)
				parts.emplace_back(a_record.partUs[p], kPartNames[p]);
			for (std::uint32_t k = 0; k < kMaxSlots && s.siteNames[k]; ++k)
				parts.emplace_back(a_record.siteUs[k], s.siteNames[k]);
			std::sort(parts.begin(), parts.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			std::string top;
			for (std::size_t i = 0; i < std::min<std::size_t>(parts.size(), 6) && parts[i].first; ++i)
				top += fmt::format("{}{} {:.1f}", top.empty() ? "" : ", ", parts[i].second, parts[i].first / 1000.0);
			logger::info("[StallProbe] update gap {:.1f} ms (update {:.1f} ms) at ({:.0f}, {:.0f}): {}", a_gapMs, a_record.durUs / 1000.0, a_record.x, a_record.y, top);
		}
	}

	bool On() noexcept
	{
		static const bool on = [] {
			if (!Switches::On("CS_STALL_PROBE"))
				return false;
			g_state = new State();
			g_state->startNs = SteadyNs();
			g_state->startTsc = __rdtsc();
			Testing::RegisterExitReport(&Report);
			org::diagnostics::RecordFrameStats::Enable(true);
			logger::info("[StallProbe] on: game updates, their parts and Presents are timed (stall-updates.csv, stall-renders.csv at exit)");
			return true;
		}();
		return on;
	}

	std::int64_t Now() noexcept
	{
		LARGE_INTEGER t{};
		::QueryPerformanceCounter(&t);
		return t.QuadPart;
	}

	Scope::Scope(CsPart a_part) noexcept :
		start(On() ? Now() : 0), part(a_part)
	{
	}

	Scope::~Scope()
	{
		if (start)
			g_state->partTicks[static_cast<std::size_t>(part)] += Now() - start;
	}

	RenderScope::RenderScope(RenderPart a_part) noexcept :
		on(On()), part(a_part)
	{
		if (on)
			t_renderOpen[static_cast<std::size_t>(part)] = Now();
	}

	RenderScope::~RenderScope()
	{
		if (!on)
			return;
		auto& open = t_renderOpen[static_cast<std::size_t>(part)];
		t_renderTicks[static_cast<std::size_t>(part)] += Now() - open;
		open = 0;
	}

	SlowScope::SlowScope(const char* a_what, const void* a_fn, std::uint32_t a_minUs) noexcept :
		start(On() ? Now() : 0), what(a_what), fn(a_fn), minUs(a_minUs)
	{
	}

	void NoteSlow(std::string_view a_text)
	{
		if (!On())
			return;
		std::string text(a_text);
		std::replace_if(text.begin(), text.end(), [](char a_c) { return a_c == '"' || a_c == ',' || a_c == ';'; }, ' ');
		if (g_state->slow.size() < 1600)
			g_state->slow += fmt::format("{}{}", g_state->slow.empty() ? "" : "; ", text);
	}

	SlowScope::~SlowScope()
	{
		if (!start)
			return;
		const auto us = ToUs(Now() - start);
		if (us < minUs)
			return;
		// Quotes and commas would break the table's cell.
		std::string name = what;
		std::replace_if(name.begin(), name.end(), [](char a_c) { return a_c == '"' || a_c == ',' || a_c == ';'; }, ' ');
		if (g_state->slow.size() < 1600)
			g_state->slow += fmt::format("{}{} {:.1f}", g_state->slow.empty() ? "" : "; ", name, us / 1000.0);
		if (us < 8000)
			return;
		static const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(L"CommunityShaders.dll"));
		if (fn)
			logger::info("[StallProbe] slow {}: CommunityShaders.dll+{:#x} {:.1f} ms", what, reinterpret_cast<std::uintptr_t>(fn) - base, us / 1000.0);
		else
			logger::info("[StallProbe] slow {}: {:.1f} ms", what, us / 1000.0);
	}

	void NameSlot(std::uint32_t a_slot, const char* a_name, bool a_counted) noexcept
	{
		if (On() && a_slot < kMaxSlots) {
			g_state->siteNames[a_slot] = a_name;
			g_state->siteCounted[a_slot] = a_counted;
			g_state->siteJob[a_slot] = std::string_view(a_name).starts_with("job ");
			if (std::string_view(a_name) == kUpdatePlayerSite)
				g_state->updatePlayerSlot = a_slot;
		}
	}

	void SiteTime(std::uint32_t a_slot, std::int64_t a_ticks) noexcept
	{
		auto& s = *g_state;
		s.siteTicks[a_slot].fetch_add(a_ticks, std::memory_order_relaxed);
		s.siteCalls[a_slot].fetch_add(1, std::memory_order_relaxed);
		// Main::UpdatePlayer (main thread): the poll it consumed is the newest one before it started.
		if (a_slot == s.updatePlayerSlot) {
			s.updatePlayerEndNs = SteadyNs();
			s.updatePlayerStartNs = s.updatePlayerEndNs - ToNs(a_ticks);
			s.updatePlayerPollNs = s.lastPollNs.load(std::memory_order_acquire);
		}
		// The movement table: the player's positions as each frame job ends, so the job that moves the body is named.
		if (s.siteJob[a_slot])
			OnLookHop(LookHop::JobEnd, static_cast<float>(a_slot));
		// The first call names the site's thread, so a sampler can be pointed at the serving thread.
		if (!s.siteThread[a_slot].exchange(::GetCurrentThreadId(), std::memory_order_relaxed))
			logger::info("[StallProbe] site {} first ran on thread {}", s.siteNames[a_slot], ::GetCurrentThreadId());
	}

	void UpdateEnd(std::int64_t a_end, std::int64_t a_ticks) noexcept
	{
		auto& s = *g_state;
		s.mainThread = ::GetCurrentThreadId();
		UpdateRecord record;
		record.endNs = ToNs(a_end);
		record.durUs = ToUs(a_ticks);
		for (std::size_t p = 0; p < kParts; ++p)
			record.partUs[p] = ToUs(std::exchange(s.partTicks[p], 0));
		for (std::uint32_t k = 0; k < kMaxSlots; ++k) {
			record.siteUs[k] = ToUs(s.siteTicks[k].exchange(0, std::memory_order_relaxed));
			record.siteCalls[k] = static_cast<std::uint16_t>(std::min<std::uint32_t>(s.siteCalls[k].exchange(0, std::memory_order_relaxed), UINT16_MAX));
		}
		// Plain D3D11 builds no snapshots, so loads are told by the loading menu in every mode.
		if (const auto& snapshot = Snapshot::Building()) {
			record.kind = static_cast<std::uint8_t>(snapshot->kind);
			record.interior = snapshot->interior;
		}
		if (auto* ui = RE::UI::GetSingleton()) {
			record.paused = ui->GameIsPaused();
			s.loadEpoch += ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) ? 1 : 0;
		}
		record.loadEpoch = s.loadEpoch;
		if (const auto* player = RE::PlayerCharacter::GetSingleton()) {
			const auto position = player->GetPosition();
			record.x = position.x;
			record.y = position.y;
		}
		const auto startNs = record.endNs - static_cast<std::int64_t>(record.durUs) * 1000;
		const auto gapNs = s.lastStartNs ? startNs - s.lastStartNs : 0;
		s.lastStartNs = startNs;
		if (gapNs >= kLiveLogNs && !record.paused)
			LogGap(record, static_cast<double>(gapNs) / 1e6);
		record.slow = std::move(s.slow);
		s.slow.clear();
		{
			std::scoped_lock lock(s.markMutex);
			record.mark = std::move(s.mark);
			s.mark.clear();
		}
		if (s.updateCount < kUpdateRecords)
			s.updates[s.updateCount++] = std::move(record);
		OnLookHop(LookHop::UpdateEnd, 0.0f);
		PoseWatch::Sample(PoseWatch::Point::UpdateEnd);
	}

	void Mark(const std::string& a_name)
	{
		if (!On())
			return;
		std::scoped_lock lock(g_state->markMutex);
		g_state->mark += g_state->mark.empty() ? a_name : " " + a_name;
	}

	void OnPresent() noexcept
	{
		if (!On())
			return;
		auto& s = *g_state;
		const auto at = s.renderCount.fetch_add(1, std::memory_order_acq_rel);
		if (at >= kRenderRecords)
			return;
		RenderRecord record;
		record.presentNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		// This render's parts, with the open ones (End's) up to now.
		const auto now = Now();
		for (std::size_t p = 0; p < kRenderParts; ++p) {
			if (t_renderOpen[p]) {
				t_renderTicks[p] += now - t_renderOpen[p];
				t_renderOpen[p] = now;
			}
			record.partUs[p] = ToUs(std::exchange(t_renderTicks[p], 0));
		}
		record.markNs = std::exchange(t_renderMarks, {});
		record.newestAtCameraNs = std::exchange(t_newestAtCamera, 0);
		record.drawnRotation = t_drawnRotation;
		record.drawnEye = t_drawnEye;
		record.haveEye = std::exchange(t_haveEye, false);
		record.alphaMain = std::exchange(t_alphaMain, std::numeric_limits<float>::quiet_NaN());
		record.alphaLane = std::exchange(t_alphaLane, std::numeric_limits<float>::quiet_NaN());
		record.valuesSeq = std::exchange(t_valuesSeq, 0);
		record.queuedPresentNs = std::exchange(t_queuedPresentNs, 0);
		record.points = t_points;
		record.havePoints = std::exchange(t_havePoints, 0u);
		record.relocations = std::exchange(t_relocations, {});
		record.renderCycles = CyclesSince(::GetCurrentThread(), t_renderCycles);
		record.submitCycles = CyclesSince(g_submitThread.load(std::memory_order_acquire), t_submitCycles);
		record.recording = org::diagnostics::RecordFrameStats::TakeAndReset();
		record.stageSwitches = s.stageSwitches.exchange(0, std::memory_order_relaxed);
		record.newestAtPresentNs = s.newestNs.load(std::memory_order_acquire);
		if (const auto& snapshot = Snapshot::Current()) {
			record.snapshot = snapshot->id;
			record.publishedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(snapshot->published.time_since_epoch()).count();
			const auto& chain = s.chains[snapshot->id % kChains];
			if (chain.id.load(std::memory_order_acquire) == snapshot->id) {
				record.pollNs = chain.pollNs;
				record.updatePlayerStartNs = chain.updatePlayerStartNs;
				record.updatePlayerEndNs = chain.updatePlayerEndNs;
				record.captureNs = chain.captureNs;
				record.rotation = chain.rotation;
			}
		}
		s.renders[at] = record;
	}

	void OnStageSwitch() noexcept
	{
		if (On())
			g_state->stageSwitches.fetch_add(1, std::memory_order_relaxed);
	}

	void OnRelocations(const RelocationCommit& a_commit) noexcept
	{
		if (On())
			t_relocations = a_commit;
	}

	void OnSubmitThread() noexcept
	{
		if (!On() || g_submitThread.load(std::memory_order_relaxed))
			return;
		if (HANDLE thread = ::OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, ::GetCurrentThreadId()))
			g_submitThread.store(thread, std::memory_order_release);
	}

	void OnInputPoll() noexcept
	{
		if (On())
			g_state->lastPollNs.store(SteadyNs(), std::memory_order_release);
	}

	void OnCapture(std::uint64_t a_snapshot, const RE::NiMatrix3& a_rotation) noexcept
	{
		if (!On())
			return;
		auto& s = *g_state;
		auto& chain = s.chains[a_snapshot % kChains];
		chain.id.store(0, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		chain.pollNs = s.updatePlayerPollNs;
		chain.updatePlayerStartNs = s.updatePlayerStartNs;
		chain.updatePlayerEndNs = s.updatePlayerEndNs;
		chain.captureNs = SteadyNs();
		chain.rotation = a_rotation;
		chain.id.store(a_snapshot, std::memory_order_release);
		OnLookHop(LookHop::Capture, Heading(a_rotation.entry), 0.0f, a_snapshot);
		PoseWatch::Sample(PoseWatch::Point::Capture);
	}

	void OnPublish(std::int64_t a_publishedNs) noexcept
	{
		if (On())
			g_state->newestNs.store(a_publishedNs, std::memory_order_release);
	}

	void MarkRender(RenderMark a_mark) noexcept
	{
		if (!On())
			return;
		t_renderMarks[static_cast<std::size_t>(a_mark)] = SteadyNs();
		if (a_mark == RenderMark::Camera)
			t_newestAtCamera = g_state->newestNs.load(std::memory_order_acquire);
	}

	void OnDrawnCamera(const RE::NiMatrix3& a_rotation, const RE::NiPoint3& a_position) noexcept
	{
		t_drawnRotation = a_rotation;
		t_drawnEye = a_position;
		t_haveEye = true;
	}

	void OnPresentationAlpha(float a_main, float a_lane) noexcept
	{
		t_alphaMain = a_main;
		t_alphaLane = a_lane;
	}

	void SetWatchedNpc(std::uint32_t a_formID) noexcept
	{
		if (!On())
			return;
		auto& s = *g_state;
		const auto k = static_cast<std::size_t>(WatchedRow::Npc);
		std::scoped_lock lock(s.watchMutex);
		s.watchedGeometry[k] = nullptr;
		s.watchedRows[k] = 0;
		s.watchedBlock[k].store(0, std::memory_order_relaxed);
		const auto physics = static_cast<std::size_t>(WatchedRow::NpcPhysics);
		s.physicsSkin[1] = nullptr;
		s.watchedGeometry[physics] = nullptr;
		s.watchedRows[physics] = 0;
		s.watchedBlock[physics].store(0, std::memory_order_relaxed);
		s.watchedNpc.store(a_formID, std::memory_order_release);
	}

	std::uint32_t WatchedNpc() noexcept
	{
		return On() ? g_state->watchedNpc.load(std::memory_order_acquire) : 0u;
	}

	void OnDrawnPoint(WatchedPoint a_point, const RE::NiPoint3& a_position) noexcept
	{
		const auto k = static_cast<std::size_t>(a_point);
		t_points[k] = a_position;
		t_havePoints |= 1u << k;
	}

	void OnActorPalette(std::uint32_t a_formID, const void* a_geometry, std::uint32_t a_boneOffset, std::uint32_t a_boneRows) noexcept
	{
		auto& s = *g_state;
		const auto row = a_formID == 0x14 ? WatchedRow::Player : a_formID && a_formID == s.watchedNpc.load(std::memory_order_acquire) ? WatchedRow::Npc :
		                                                                                                                                 WatchedRow::kCount;
		if (row == WatchedRow::kCount)
			return;
		{
			std::scoped_lock lock(s.watchMutex);
			if (row == WatchedRow::Player)
				s.playerBlocks[a_boneOffset] = { a_boneRows, SteadyNs() };
			const std::size_t who = row == WatchedRow::Player ? 0 : 1;
			if (a_geometry && a_geometry == s.physicsSkin[who]) {
				const auto physics = static_cast<std::size_t>(who ? WatchedRow::NpcPhysics : WatchedRow::PlayerPhysics);
				s.watchedGeometry[physics] = a_geometry;
				s.watchedRows[physics] = a_boneRows;
				s.watchedBlock[physics].store((std::uint64_t(a_boneOffset) << 32) | a_boneRows, std::memory_order_release);
				return;
			}
		}
		// The geometry with the most bones (the body) keeps the watch while it is sampled; a later sample of it updates its block. One
		// not sampled for a second (unequipped, or the 3D rebuilt) gives the watch up.
		const auto k = static_cast<std::size_t>(row);
		const auto now = SteadyNs();
		std::scoped_lock lock(s.watchMutex);
		if (s.watchedGeometry[k] != a_geometry && a_boneRows <= s.watchedRows[k] && now - s.watchedSeenNs[k] < 1'000'000'000)
			return;
		s.watchedSeenNs[k] = now;
		s.watchedGeometry[k] = a_geometry;
		s.watchedRows[k] = a_boneRows;
		s.watchedBlock[k].store((std::uint64_t(a_boneOffset) << 32) | a_boneRows, std::memory_order_release);
	}

	void OnPhysicsSkin(std::uint32_t a_formID, const void* a_geometry) noexcept
	{
		if (!On() || !a_geometry)
			return;
		auto& s = *g_state;
		const std::size_t who = a_formID == 0x14 ? 0 : a_formID && a_formID == s.watchedNpc.load(std::memory_order_acquire) ? 1 : 2;
		if (who > 1)
			return;
		std::scoped_lock lock(s.watchMutex);
		// The newest skin named takes the watch: one moved while its 3D attached may be gone since.
		s.physicsSkin[who] = a_geometry;
	}

	void OnTextureWatch(const TextureWatch& a_watch) noexcept
	{
		if (!On())
			return;
		auto& s = *g_state;
		std::scoped_lock lock(s.textureMutex);
		// About half an hour at 144 renders a second.
		if (s.textures.size() < (1u << 18))
			s.textures.push_back(a_watch);
	}

	std::vector<std::pair<std::uint32_t, std::uint32_t>> PlayerBlocks() noexcept
	{
		std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
		if (!On())
			return out;
		auto& s = *g_state;
		const auto now = SteadyNs();
		std::scoped_lock lock(s.watchMutex);
		for (auto it = s.playerBlocks.begin(); it != s.playerBlocks.end();) {
			if (now - it->second.second > 1'000'000'000) {
				it = s.playerBlocks.erase(it);
				continue;
			}
			out.emplace_back(it->first, it->second.first);
			++it;
		}
		return out;
	}

	std::pair<std::uint32_t, std::uint32_t> WatchedBlock(WatchedRow a_row) noexcept
	{
		const auto block = g_state->watchedBlock[static_cast<std::size_t>(a_row)].load(std::memory_order_acquire);
		return { static_cast<std::uint32_t>(block >> 32), static_cast<std::uint32_t>(block) };
	}

	void OnValuesKick(std::uint64_t a_seq) noexcept
	{
		t_valuesSeq = a_seq;
	}

	void OnValuesJob(const ValuesJob& a_job) noexcept
	{
		if (!On())
			return;
		auto& s = *g_state;
		const auto at = s.valuesJobCount.load(std::memory_order_relaxed);
		if (at >= kValuesJobs)
			return;
		s.valuesJobs[at] = a_job;
		s.valuesJobCount.store(at + 1, std::memory_order_release);
	}

	void NameValuesPool(std::size_t a_index, const char* a_name) noexcept
	{
		if (On() && a_index < kValuesPools)
			g_state->valuesPoolNames[a_index].store(a_name, std::memory_order_release);
	}

	void OnQueuedPresentWait(std::int64_t a_ns) noexcept
	{
		t_queuedPresentNs += a_ns;
	}

	void OnDrawnRows(std::uint64_t a_seq, const std::array<RE::NiPoint3, kWatched>& a_at, const std::array<float, kWatched>& a_heading,
		const std::array<float, kWatched>& a_newestHeading, const std::array<bool, kWatched>& a_have) noexcept
	{
		auto& rows = g_state->drawnRows[a_seq % kDrawnRows];
		rows.seq.store(0, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		rows.at = a_at;
		rows.heading = a_heading;
		rows.newestHeading = a_newestHeading;
		rows.have = a_have;
		rows.seq.store(a_seq, std::memory_order_release);
	}

	void OnLookStep(std::int32_t a_counts, std::int32_t a_countsY) noexcept
	{
		if (!On())
			return;
		std::scoped_lock lock(g_state->lookMutex);
		g_state->looks.push_back({ SteadyNs(), a_counts, a_countsY });
	}

	void OnGroupPart(GroupPart a_part, std::int64_t a_beginNs, std::int64_t a_endNs, std::uint64_t a_id, std::uint32_t a_value, std::uint32_t a_value2,
		const char* a_name, std::int64_t a_cycles) noexcept
	{
		if (!On())
			return;
		auto& s = *g_state;
		const auto at = s.groupPartCount.fetch_add(1, std::memory_order_relaxed);
		if (at >= kGroupParts)
			return;
		s.groupParts[at] = { a_beginNs, a_endNs, a_cycles, a_id, a_name, ::GetCurrentThreadId(), a_value, a_value2, a_part };
	}

	std::int64_t ClockNs() noexcept
	{
		return SteadyNs();
	}

	std::int64_t ThreadCycles() noexcept
	{
		ULONG64 cycles = 0;
		::QueryThreadCycleTime(::GetCurrentThread(), &cycles);
		return static_cast<std::int64_t>(cycles);
	}

	GroupPartScope::GroupPartScope(GroupPart a_part, std::uint64_t a_id) noexcept :
		part(a_part), id(On() ? a_id : 0)
	{
		if (id) {
			begin = SteadyNs();
			cycles = ThreadCycles();
		}
	}

	GroupPartScope::~GroupPartScope()
	{
		if (id)
			OnGroupPart(part, begin, SteadyNs(), id, value, value2, nullptr, ThreadCycles() - cycles);
	}

	void OnLookHop(LookHop a_hop, float a_value, float a_value2, std::uint64_t a_id) noexcept
	{
		if (!On())
			return;
		auto& s = *g_state;
		const auto at = s.hopCount.fetch_add(1, std::memory_order_relaxed);
		if (at >= kHops)
			return;
		const auto* player = RE::PlayerCharacter::GetSingleton();
		// The world camera's yaw as CS's capture computes it.
		float camera = 0.0f, cameraPitch = 0.0f;
		if (const auto* worldCamera = RE::Main::WorldRootCamera()) {
			const auto& rotation = worldCamera->world.rotate;
			camera = Heading(rotation.entry);
			cameraPitch = Elevation(rotation.entry);
		}
		// The third-person state's targetYaw when it is the current state, and the yaw of the player's current 3D root (first person:
		// the first-person skeleton) as the world rotation's first column.
		float target = 0.0f, node = 0.0f;
		if (auto* playerCamera = RE::PlayerCamera::GetSingleton()) {
			if (playerCamera->IsInThirdPerson())
				target = static_cast<const RE::ThirdPersonState*>(playerCamera->currentState.get())->targetYaw;
			if (player)
				if (const auto* root = const_cast<RE::PlayerCharacter*>(player)->Get3D(playerCamera->IsInFirstPerson())) {
					const auto& rotation = root->world.rotate;
					node = std::atan2(rotation.entry[0][0], rotation.entry[1][0]);
				}
		}
		Hop hop{ SteadyNs(), ::GetCurrentThreadId(), a_hop, player ? player->data.angle.z : 0.0f, a_value, a_value2, camera, target, node, a_id };
		hop.pitch = player ? player->data.angle.x : 0.0f;
		hop.cameraPitch = cameraPitch;
		if (const auto* worldCamera = RE::Main::WorldRootCamera())
			hop.cameraAt = worldCamera->world.translate;
		if (player) {
			hop.location = player->data.location;
			// The root bone is looked up on the main thread only (the walk is not safe beside a 3D change) and held.
			auto* third = const_cast<RE::PlayerCharacter*>(player)->Get3D(false);
			if (third && third != s.boneRoot && s.mainThread && ::GetCurrentThreadId() == s.mainThread) {
				s.boneRoot = third;
				if (auto* found = third->GetObjectByName("NPC Root [Root]")) {
					s.bonesHeld.emplace_back(found);
					s.bone.store(found, std::memory_order_release);
				}
			}
			if (third)
				hop.root = third->world.translate;
			if (const auto* bone = s.bone.load(std::memory_order_acquire))
				hop.bone = bone->world.translate;
			// Not beside the lane tail's Havok step (async Havok): the read would wait for it. The column keeps its last value.
			if (const auto* controller = player->GetCharController(); controller && Simulation::Physics::QuietBegin()) {
				RE::hkVector4 position;
				controller->GetPosition(position, false);
				Simulation::Physics::QuietEnd();
				const float scale = RE::bhkWorld::GetWorldScaleInverse();
				const float* quad = reinterpret_cast<const float*>(&position.quad);  // m128_f32 is MSVC-only
				hop.controller = { quad[0] * scale, quad[1] * scale, quad[2] * scale };
			} else if (at > 0)
				hop.controller = s.hops[at - 1].controller;
		}
		s.hops[at] = hop;
	}

	namespace
	{
		// The look hops' hooks (with the stall probe).
		struct PlayerUpdate
		{
			static void thunk(RE::PlayerCharacter* a_player, float a_delta)
			{
				// The "look" command's angle step: straight into the player's yaw, before this update reads it.
				if (const auto counts = Testing::TakeLookAngle()) {
					OnLookStep(counts);
					a_player->data.angle.z += static_cast<float>(counts) * 0.00025f;
				}
				OnLookHop(LookHop::PlayerIn, a_delta);
				func(a_player, a_delta);
				OnLookHop(LookHop::PlayerOut, 0.0f);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// MovementHandlerAgentPlayerControls (SE 0x1406fba80, AE 0x140791120): reads the look vector's x and writes the rotation
		// speed into the movement data (a_data[1] + 0x18).
		struct PlayerControlsAgent
		{
			static void thunk(void* a_agent, std::uintptr_t* a_data)
			{
				const auto* controls = RE::PlayerControls::GetSingleton();
				OnLookHop(LookHop::AgentIn, controls ? controls->data.lookInputVec.x : 0.0f);
				func(a_agent, a_data);
				OnLookHop(LookHop::AgentOut, *reinterpret_cast<const float*>(a_data[1] + 0x18));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// The player's BSTEventSink<BSTransformDeltaEvent> (SE 0x14060afa0, AE 0x14069ef20): the animation's root motion.
		struct TransformDelta
		{
			static std::uint64_t thunk(void* a_sink, void* a_event, void* a_source)
			{
				OnLookHop(LookHop::DeltaIn, 0.0f);
				const auto result = func(a_sink, a_event, a_source);
				OnLookHop(LookHop::DeltaOut, 0.0f);
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <int Kind>
		struct CameraStateUpdate
		{
			static void thunk(RE::TESCameraState* a_state, RE::BSTSmartPointer<RE::TESCameraState>& a_next)
			{
				OnLookHop(LookHop::CameraState, static_cast<float>(Kind));
				func(a_state, a_next);
				if constexpr (Kind == 1) {
					// The second value is the collision blend (collisionPosValid, written by AE 0x1408e8640): 0 when the camera caster hit
					// this update (the camera snapped in), rising to 1 as it eases back out, FLT_MAX when no blend runs.
					const auto* third = static_cast<const RE::ThirdPersonState*>(a_state);
					OnLookHop(LookHop::CameraOut, third->currentYaw, third->collisionPosValid);
				} else {
					OnLookHop(LookHop::CameraOut, 0.0f);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* The Non render-safe AI job's player part (AE 40522) updates the third-person 3D at +0x94, then waits for stage event 7 and
		* updates the first-person 3D. Its job list starts after stage event 6 (the world view drawn).
		*/
		struct PlayerThirdPersonUpdate
		{
			static void thunk(RE::NiAVObject* a_root, RE::NiUpdateData* a_data)
			{
				func(a_root, a_data);
				OnLookHop(LookHop::PlayerMoved, 0.0f);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	namespace
	{
		/**
		* @brief SetJobTaskEvent (SE 68165, AE 69514) in plain D3D11. In graph mode the side effects detour it and log the hop there.
		*/
		struct StageEvent
		{
			static void thunk(std::uint32_t a_stage)
			{
				func(a_stage);
				if (a_stage >= 5 && a_stage <= 9)
					OnLookHop(LookHop::Stage, static_cast<float>(a_stage));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallLookHops()
	{
		if (REL::Module::IsVR() || !On())
			return;
		// The player's third-person 3D update in the Non render-safe AI job (AE only: the call's place is known there).
		if (REL::Module::IsAE()) {
			const auto call = REL::ID(40522).address() + 0x94;
			if (*reinterpret_cast<const std::uint8_t*>(call) != 0xE8) {
				logger::error("[StallProbe] AE 40522 has no call at +0x94: the player's third-person 3D update is not hooked");
			} else {
				stl::write_thunk_call<PlayerThirdPersonUpdate>(call);
				logger::info("[StallProbe] the player's third-person 3D update (AE 40522 +0x94) is hooked");
			}
		}
		if (!RenderGraph::Engine::GraphMode())
			stl::detour_thunk<StageEvent>(REL::RelocationID(68165, 69514));
		logger::info(
			"[StallProbe] look hops: hooking PlayerCharacter::Update, the player-controls movement agent, the player's transform "
			"delta sink and the camera states' Update");
		stl::write_vfunc<0xAD, PlayerUpdate>(RE::VTABLE_PlayerCharacter[0]);
		stl::write_vfunc<0x2, PlayerControlsAgent>(RE::VTABLE_MovementHandlerAgentPlayerControls[1]);
		stl::write_vfunc<0x1, TransformDelta>(RE::VTABLE_PlayerCharacter[7]);
		stl::write_vfunc<0x3, CameraStateUpdate<1>>(RE::VTABLE_ThirdPersonState[0]);
		stl::write_vfunc<0x3, CameraStateUpdate<2>>(RE::VTABLE_FirstPersonState[0]);
	}
}

#endif
