// The simulation lane's reports and diagnostics: the 10 s window line, the tail's exit report, the CS_SIM_LANE_WATCH data
// breakpoints on the frame-delta globals and the CS_SIM_LANE_PROBE hit counts.

#include "Simulation/Lane.h"
#include "Simulation/LaneInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <TlHelp32.h>

namespace Simulation::Lane
{
	using namespace detail;

	namespace detail
	{
		void LogWindow()
		{
			const auto now = std::chrono::steady_clock::now();
			const double seconds = std::chrono::duration<double>(now - g_window.start).count();
			if (seconds < 10.0)
				return;
			const auto& w = g_window;
			const double lane = (std::max<double>)(static_cast<double>(w.lanePasses), 1.0);
			const double mainOnly = (std::max<double>)(static_cast<double>(w.mainOnly), 1.0);
			logger::info("[Lane] window: {} ({} Hz); {:.1f} passes/s, {:.1f} lane steps/s, {:.1f} main-only/s; lane step {:.2f} ms game, {:.2f} ms real; pass {:.2f} ms; "
						 "lane pass {:.2f} ms, main-only pass {:.2f} ms, longest {:.2f} ms; lane pass CPU {:.2f}, present wait {:.2f}, frame-job wait {:.2f}, player first {:.2f} + {:.2f} ms; "
						 "main-only pass CPU {:.2f}, present wait {:.2f}, frame-job wait {:.2f} ms",
				GetMode() == Mode::Decoupled ? "decoupled" : "lockstep", GetRate(), w.passes / seconds, w.lanePasses / seconds, w.mainOnly / seconds,
				1000.0 * w.laneGame / lane, 1000.0 * w.laneReal / lane, 1000.0 * w.mainReal / (std::max<double>)(static_cast<double>(w.passes), 1.0),
				w.lanePassMs / lane, w.mainPassMs / mainOnly, w.longestMs, w.laneCpuMs / lane, w.lanePresentMs / lane, w.laneJobWaitMs / lane, w.lanePlayerMs / lane, w.laneMoveAnimMs / lane,
				w.mainCpuMs / mainOnly, w.mainPresentMs / mainOnly, w.mainJobWaitMs / mainOnly);
			g_window = {};
			g_window.start = now;
		}

		DeltaWatch g_watch;
	}

	namespace
	{
		LONG CALLBACK OnDebugTrap(EXCEPTION_POINTERS* a_info)
		{
			if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
				return EXCEPTION_CONTINUE_SEARCH;
			auto* context = a_info->ContextRecord;
			const auto which = context->Dr6 & 0xF;
			if (!which)
				return EXCEPTION_CONTINUE_SEARCH;
			context->Dr6 = 0;
			if (!g_watch.window.load(std::memory_order_acquire)) {
				g_watch.outside.fetch_add(1, std::memory_order_relaxed);
				return EXCEPTION_CONTINUE_EXECUTION;
			}
			const std::size_t index = (which & 1) ? 0 : (which & 2) ? 1 : (which & 4) ? 2 : 3;
			std::scoped_lock lock(g_watch.mutex);
			++g_watch.hits[static_cast<std::uintptr_t>(context->Rip)][index];
			return EXCEPTION_CONTINUE_EXECUTION;
		}
	}

	namespace detail
	{
		/** @brief Sets the data breakpoints on every thread of the process but the main one. Main thread, once. */
		void ArmDeltaWatch()
		{
			g_watch.armed = true;
			g_watch.mainThread = GetCurrentThreadId();
			if (!AddVectoredExceptionHandler(1, &OnDebugTrap)) {
				logger::warn("[Lane] watch: no vectored handler; the delta watch is off");
				return;
			}
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snapshot == INVALID_HANDLE_VALUE)
				return;
			THREADENTRY32 entry{ .dwSize = sizeof(entry) };
			const DWORD process = GetCurrentProcessId();
			for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
				if (entry.th32OwnerProcessID != process || entry.th32ThreadID == g_watch.mainThread)
					continue;
				const HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
				if (!thread)
					continue;
				if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
					CONTEXT context{};
					context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
					if (GetThreadContext(thread, &context)) {
						context.Dr0 = reinterpret_cast<DWORD64>(g_delta);
						// realTimeDelta has no reader in the tail; the Havok world's step time (just below its frame delta) is watched instead.
						context.Dr1 = reinterpret_cast<DWORD64>(g_havokFrameDelta ? g_havokFrameDelta - 1 : g_realDelta);
						context.Dr2 = reinterpret_cast<DWORD64>(g_frameAnimTime);
						context.Dr3 = reinterpret_cast<DWORD64>(g_havokFrameDelta);
						// L0-L3 on; each read or write (RW 11) of 4 bytes (LEN 11).
						context.Dr7 = (1ull << 0) | (1ull << 2) | (1ull << 4) | (0xFull << 16) | (0xFull << 20) | (0xFull << 24) | (g_havokFrameDelta ? (1ull << 6) | (0xFull << 28) : 0ull);
						if (SetThreadContext(thread, &context))
							g_watch.threads.fetch_add(1, std::memory_order_relaxed);
					}
					ResumeThread(thread);
				}
				CloseHandle(thread);
			}
			CloseHandle(snapshot);
			logger::info("[Lane] watch: data breakpoints on the frame-delta globals on {} threads", g_watch.threads.load());
		}

		std::string DeltaWatchLines()
		{
			if (!g_watch.on)
				return {};
			std::vector<std::pair<std::uintptr_t, std::array<std::uint64_t, 4>>> sorted;
			{
				std::scoped_lock lock(g_watch.mutex);
				sorted.assign(g_watch.hits.begin(), g_watch.hits.end());
			}
			const auto total = [](const auto& a_item) { return a_item.second[0] + a_item.second[1] + a_item.second[2] + a_item.second[3]; };
			std::ranges::sort(sorted, [&](const auto& a, const auto& b) { return total(a) > total(b); });
			auto out = fmt::format("[Lane] watch: {} windows (lane passes' frame-job waits, or overlapped tails from list 4's end to the join), {} threads armed, {} hits outside the windows; readers in the windows:",
				g_watch.windows.load(), g_watch.threads.load(), g_watch.outside.load());
			const auto base = REL::Module::get().base();
			for (const auto& [rip, counts] : sorted) {
				HMODULE module = nullptr;
				char name[MAX_PATH] = "?";
				if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(rip), &module))
					GetModuleFileNameA(module, name, MAX_PATH);
				const std::string_view file(name);
				const auto slash = file.find_last_of("\\/");
				out += fmt::format("\n  {:#x} ({} +{:#x}; game {:#x}): delta {}, Havok step time {}, QFrameAnimTime {}, Havok frame delta {}", rip, file.substr(slash == std::string_view::npos ? 0 : slash + 1),
					rip - reinterpret_cast<std::uintptr_t>(module), rip - base + 0x140000000, counts[0], counts[1], counts[2], counts[3]);
			}
			return out;
		}

		HitProbe g_hitProbe;
		bool g_probing = false;
	}

	namespace detail::Tail
	{
		namespace
		{
			constexpr const char* kJobNames[kJobs] = { "Garbage", "Ref movement", "Havok reset", "Poll controls", "Post process", "Face morphing", "Post reset", "VM render-safe", "IO" };
			constexpr const char* kSiteNames[] = { "entry", "temp effects", "epilogue" };

			std::string WriteCallers()
			{
				std::scoped_lock lock(g_writeCallersLock);
				std::string out;
				const auto base = REL::Module::get().base();
				for (const auto& [caller, count] : g_writeCallers) {
					const bool game = caller >= base && caller < base + 0x10000000;
					out += fmt::format("{}{:#x}{} x{}", out.empty() ? "; their callers: " : ", ", game ? caller - base + 0x140000000 : caller, game ? "" : " (not the game)", count);
				}
				return out;
			}

			/** @brief The read windows by site, for the sites that opened one. */
			std::string SiteWindows()
			{
				const auto& s = g_stats;
				std::string out;
				for (std::size_t i = 0; i < std::size(kSiteNames); ++i) {
					const auto windows = s.siteWindows[i].load();
					if (!windows)
						continue;
					out += fmt::format("{}{} {} (the main thread waited for writers {} times, {:.3f} ms in all; writers waited {} times, {:.3f} ms in all)",
						out.empty() ? "; read windows by site: " : ", ", kSiteNames[i], windows, s.siteWaits[i].load(), s.siteWaitNs[i].load() / 1e6,
						s.siteWriterWaits[i].load(), s.siteWriterWaitNs[i].load() / 1e6);
				}
				return out;
			}
		}
	}

	namespace detail
	{
		namespace Tail
		{
			std::string StatsLine()
			{
				const auto& s = g_stats;
				const auto steps = (std::max<std::uint64_t>)(s.steps.load(), 1);
				const auto joins = (std::max<std::uint64_t>)(s.joins.load(), 1);
				const auto windows = (std::max<std::uint64_t>)(s.windows.load(), 1);
				std::string skipped;
				for (std::uint32_t j = 0; j < kJobs; ++j)
					skipped += fmt::format("{}{} {}", j ? ", " : "", kJobNames[j], g_skipped[j].load());
				return fmt::format(
					"[Lane] tail: {} overlapped steps ({} read patches); list 4 wait {:.3f} ms a step, head jobs {:.3f} ms; the tail ran {:.3f} ms a step after its release "
					"(at most {:.3f}); {} joins ({} at the lane pass, {} done at a pass start, {} special, {} for idle callbacks, {} other; {} waited), join wait {:.3f} ms, join work {:.3f} ms; "
					"{} stage resets kept; {} UI pumps on the main thread; read windows {} ({} waited, {:.4f} ms a window, at most {:.3f} ms); writers {} ({} waited, {:.3f} ms "
					"in all); writers inside a window {}; mounted joins {}; jobs deferred or skipped: {}; scene writes on other threads while reading: {} NPC roots, {} nodes "
					"(beside a tail, any time: {} NPC roots)",
					s.steps.load(), g_cavesPatched, s.list4WaitNs.load() / 1e6 / steps, s.headNs.load() / 1e6 / steps, s.tailNs.load() / 1e6 / steps, s.tailMaxNs.load() / 1e6,
					s.joins.load(), s.joinsAtLane.load(), s.joinsDone.load(), s.joinsSpecial.load(), s.joinsIdle.load(), s.joinsOther.load(), s.joinsWaited.load(), s.joinWaitNs.load() / 1e6 / joins,
					s.joinWorkNs.load() / 1e6 / joins, s.resetsSkipped.load(), s.uiPumps.load(), s.windows.load(), s.windowWaits.load(), s.windowWaitNs.load() / 1e6 / windows,
					s.windowWaitMaxNs.load() / 1e6, s.writers.load(), s.writerWaits.load(), s.writerWaitNs.load() / 1e6, s.windowBreaches.load(), s.mountedJoins.load(), skipped, g_npcRootWrites.load(), g_nodeWrites.load(),
					g_npcRootWritesBeside.load()) +
				       (g_async ? fmt::format("; async: {} steps, head jobs at a tick or pass start {} and at a join {} ({:.3f} ms after list 4's end on average, at most {:.3f}), joins that waited for "
											  "list 4 {} ({:.3f} ms), step proper outside the writer span {} times ({} waited {:.3f} ms to take it back), player ragdoll post physics at the join {}, "
											  "texture flips owed at the join {}",
									  s.asyncSteps.load(), s.headsAtTick.load(), s.headsAtJoin.load(),
									  s.headDelayNs.load() / 1e6 / (std::max<std::uint64_t>)(s.headsAtTick.load() + s.headsAtJoin.load(), 1), s.headDelayMaxNs.load() / 1e6,
									  s.joinList4Waits.load(), s.joinList4Ns.load() / 1e6, s.stepPauses.load(), s.stepResumeWaits.load(), s.stepResumeNs.load() / 1e6,
									  s.playerRagdolls.load(), s.flipsAtJoin.load()) :
								  std::string{}) +
				       fmt::format("; FaceGen housekeeping put off {}, run at the join {}; world batch ends put off {}, ended at a join {}; water collision updates put off {}, run at a join {}; water phantoms cleared of a freed current array {}", s.faceGenDeferred.load(), s.faceGenAtJoin.load(), s.batchEndsDeferred.load(), s.batchEndsAtJoin.load(), s.waterDeferred.load(), s.waterAtJoin.load(), s.waterCurrentsCleared.load()) + SiteWindows() + WriteCallers();
			}
		}
	}
}
