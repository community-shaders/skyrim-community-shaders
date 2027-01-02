#include "HangWatchdog.h"
#include "Utils/Clocks.h"
#include "Utils/Format.h"
#include "Utils/MenuState.h"
#include "Utils/Modules.h"
#include "Utils/PlayerWait.h"
#include "Utils/Switches.h"

#include "CrashDump.h"
#include "Diagnostics/History/MemoryHistory.h"
#include "Diagnostics/MainThreadStacks.h"
#include "Globals.h"
#include "RenderGraph/Native/Presentation.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "ShaderCache.h"
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <rhi_interop.h>
#include <rhi_interop_vulkan.h>

#include <algorithm>
#include <thread>

namespace HangWatchdog
{
	namespace
	{
		constexpr std::uint64_t kDefaultSeconds = 15;
		constexpr int kMaxReports = 3;
		constexpr std::uint64_t kMainStopMs = 5000;         // the main thread's stack is logged
		constexpr std::uint64_t kProbeMs = 3000;            // the queues are described, well before the report
		constexpr std::size_t kKeptReports = 6;             // files on disk
		constexpr std::uint32_t kHelperTimeoutMs = 180000;  // a dump of a large process can take a while

		std::atomic<bool> started{ false };
		std::atomic<bool> ignored{ false };                  // Ignore ran: the process is ending
		std::atomic<bool> watching{ false };                 // its settings are read: the beats count
		std::atomic<std::uint64_t> lastBeat{ 0 };            // Util::AwakeMs() at the last Present; 0 before the first after Start
		std::atomic<std::uint32_t> renderThread{ 0 };        // the thread of the last Present
		std::uint64_t thresholdMs = kDefaultSeconds * 1000;  // 0: no reports
		std::atomic<std::uint64_t> lastMainUpdate{ 0 };      // Util::AwakeMs() at the last game update; 0 before the first after Start
		std::atomic<std::uint64_t> progressEvents{ 0 };      // loading progress: cells attached

		class CellAttachSink final : public RE::BSTEventSink<RE::TESCellAttachDetachEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESCellAttachDetachEvent*, RE::BSTEventSource<RE::TESCellAttachDetachEvent>*) override
			{
				progressEvents.fetch_add(1, std::memory_order_relaxed);
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		/** @brief Shaders compiled and cells attached. A change is a beat. */
		std::uint64_t Progress()
		{
			auto* cache = globals::shaderCache;
			return progressEvents.load(std::memory_order_relaxed) + (cache ? cache->GetCompletedTasks() : 0);
		}

		/** @brief The engine's message loop sleeps then instead of updating and drawing. The foreground does not tell, under bAlwaysActive. */
		bool EngineDeactivated()
		{
			const auto* main = RE::Main::GetSingleton();
			return main && !main->GetRuntimeData().gameActive;
		}

		void PruneReports(const std::filesystem::path& a_dir)
		{
			std::vector<std::filesystem::directory_entry> reports;
			std::error_code error;
			for (const auto& entry : std::filesystem::directory_iterator(a_dir, error))
				if (entry.is_regular_file() && entry.path().filename().native().starts_with(L"CommunityShaders-Hang-"))
					reports.push_back(entry);
			std::ranges::sort(reports, [](const auto& a, const auto& b) { return a.path().filename() > b.path().filename(); });
			// Two files a report: the .dmp and the .txt.
			for (std::size_t i = kKeptReports * 2; i < reports.size(); ++i)
				std::filesystem::remove(reports[i].path(), error);
		}

		/** @brief A thread's name and whether it still runs. Windows reuses ids, so a dead owner's id can name another thread. */
		std::string DescribeThread(std::uint32_t a_thread)
		{
			const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, a_thread);
			if (!thread)
				return GetLastError() == ERROR_INVALID_PARAMETER ? fmt::format("thread {}, which no longer exists", a_thread) :
				                                                   fmt::format("thread {} (it could not be opened)", a_thread);
			std::string name;
			if (wchar_t* wide = nullptr; SUCCEEDED(::GetThreadDescription(thread, &wide)) && wide) {
				char text[128]{};
				if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, text, static_cast<int>(sizeof(text)) - 1, nullptr, nullptr))
					name = text;
				LocalFree(wide);
			}
			const bool ended = WaitForSingleObject(thread, 0) == WAIT_OBJECT_0;
			CloseHandle(thread);
			return fmt::format("thread {}{}{}", a_thread, name.empty() ? "" : fmt::format(" \"{}\"", name), ended ? ", which has ended" : "");
		}

		/**
		 * @brief Who holds the engine's global spin locks, which the minidump leaves out. An owner whose stack is in none of the lock's
		 * functions left it locked.
		 */
		void LogEngineLocks()
		{
			struct EngineLock
			{
				const char* name;
				REL::RelocationID id;
			};
			// Named by us after the functions that take them. After a game update check that an owner is inside such a function.
			const EngineLock locks[] = {
				{ "queued level checks", REL::RelocationID(517924, 404440) },
				{ "ActivateRef", REL::RelocationID(514940, 401080) },
				{ "terrain manager", REL::RelocationID(516179, 402330) },
			};
			for (const auto& lock : locks) {
				// BSSpinLock's words: the owning thread, then how many times it took the lock. Read without the lock, so they can be torn.
				const auto* words = reinterpret_cast<const volatile std::uint32_t*>(lock.id.address());
				const std::uint32_t owner = words[0], count = words[1];
				if (!owner && !count)
					logger::critical("[HANG] engine lock '{}': free", lock.name);
				else
					logger::critical("[HANG] engine lock '{}': held {} time(s) by {}", lock.name, count, owner ? DescribeThread(owner) : "no recorded thread");
			}
		}

		void WriteFiles(std::string_view a_why, std::uint32_t a_thread)
		{
			const auto dir = logger::log_directory();
			if (!dir)
				return;
			const auto base = *dir / ("CommunityShaders-Hang-" + Util::FileStamp());
			const auto text = std::filesystem::path(base).concat(".txt"), dump = std::filesystem::path(base).concat(".dmp");
			logger::critical("[HANG] {}; writing every thread's stack to {}", a_why, text.filename().string());
			LogEngineLocks();
			if (auto* host = RenderGraphRuntime::Get().Host()) {
				// The runs in flight and what each waits for, read racily.
				logger::critical("[HANG] render graph host state: {}", host->DescribeAsyncState());
				// Each command list's last begun and finished marker (DXVK_DEBUG=hang, Vulkan only). A begun marker is written at the top of the
				// pipe, so a list "in flight" at a pass's begin can still be draining the pass before it.
				const auto lines = rhi::vulkan::DumpCrashDiagnostics(host->Device(), false);
				logger::critical("[HANG] render graph crash markers: {} lines logged above", lines);
				if (const auto timelines = rhi::dx12::DumpTimelineHistories(host->Device()))
					logger::critical("[HANG] D3D12 timelines: {} logged above (a wait whose value is past its timeline's completed one blocks its queue)", timelines);
			}
			spdlog::default_logger()->flush();
			PruneReports(*dir);
			const auto begin = Util::AwakeMs();
			std::uint32_t error = 0;
			switch (CrashDump::RequestHangDump(a_thread, dump, text, kHelperTimeoutMs, error)) {
			case CrashDump::HangDumpResult::Written:
				logger::critical("[HANG] wrote {} and {} in {:.1f} s", text.filename().string(), dump.filename().string(), (Util::AwakeMs() - begin) / 1000.0);
				break;
			case CrashDump::HangDumpResult::Failed:
				logger::error("[HANG] the crash dump helper could not write {} (Win32 error {}); see {} for the stacks, if written", dump.filename().string(), error,
					text.filename().string());
				break;
			case CrashDump::HangDumpResult::NoHelper:
				logger::error("[HANG] the crash dump helper is not running: no report");
				break;
			case CrashDump::HangDumpResult::NoAnswer:
				logger::error("[HANG] the crash dump helper did not answer within {} s: no report", kHelperTimeoutMs / 1000);
				break;
			case CrashDump::HangDumpResult::Crashing:
				logger::error("[HANG] a crash dump is being written: no report");
				break;
			}
			spdlog::default_logger()->flush();
		}

		/**
		 * @brief Each D3D12 queue's first unfinished submission and the fences it waits for. A queue held although they all passed lost its
		 * wake-up or is held by something else. Present counts that stay frozen while presents are queued mean presentation holds the frames.
		 */
		void ProbeQueues()
		{
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return;
			const auto before = rhi::dx12::DescribeStalledQueues(host->Device(), false);
			if (before.empty())
				return;
			logger::warn("[HANG] presents stopped {} s ago; D3D12 queues: {}", kProbeMs / 1000, before);
			logger::warn("[HANG] presentation: {}", RenderGraph::Engine::Native::Presentation::Get().Describe());
		}

		/** @brief Logs the main thread's stack once a stop, and the stop's end. The watchdog's thread. */
		class MainThreadWatch
		{
		public:
			/** @brief a_excused: the last tick that counts as an update without one (loading progress, a deactivated game). */
			void Check(std::uint64_t a_now, std::uint64_t a_excused)
			{
				const auto update = lastMainUpdate.load(std::memory_order_acquire);
				if (!update)
					return;
				if (sampled && update != stoppedAt) {
					logger::warn("[HANG] the game updates again; it had stopped for {:.1f} s", (update - stoppedAt) / 1000.0);
					sampled = false;
				}
				// A load runs inside one update, so it is no stop.
				using Util::MenuState::Menu;
				if (Util::MenuState::Open(Menu::Loading) || Util::MenuState::Open(Menu::Main))
					excused = a_now;
				const auto since = (std::max)({ update, excused, a_excused });
				if (sampled || a_now < since + kMainStopMs || IsDebuggerPresent() || ignored.load(std::memory_order_relaxed))
					return;
				sampled = true;
				stoppedAt = update;
				std::string error;
				const auto frames = Diagnostics::MainThreadStacks::SampleOnce(error);
				std::string stack;
				for (const auto frame : frames)
					stack += fmt::format("\n    {}", Util::ModuleOffset(frame));
				logger::warn("[HANG] the game has not updated for {:.1f} s; the main thread (thread {}) is at:{}", (a_now - update) / 1000.0,
					Diagnostics::MainThreadStacks::MainThread(), frames.empty() ? " unknown, " + error : stack);
				logger::warn("[HANG] {}", Diagnostics::History::Memory::Now());
				spdlog::default_logger()->flush();
			}

		private:
			bool sampled = false;         // this stop's stack was logged
			std::uint64_t stoppedAt = 0;  // the last update before it
			std::uint64_t excused = 0;    // the last tick under a loading screen or the main menu
		};

		void Watch()
		{
			SetThreadDescription(GetCurrentThread(), L"CS hang watchdog");
			int reports = 0;
			bool probed = false;   // the current stall's queues were described
			bool stalled = false;  // the current stall was reported (or found, past the report limit)
			std::uint64_t lastMinuteLogged = 0;
			std::uint64_t lastProgress = Progress(), lastProgressTick = 0, lastExcusedTick = 0;
			MainThreadWatch mainWatch;
			for (;;) {
				Diagnostics::MainThreadStacks::WaitAndSample(1000, lastMainUpdate);
				Diagnostics::History::Memory::Tick();
				if (!thresholdMs)
					continue;
				if (const auto progress = Progress(); progress != lastProgress) {
					lastProgress = progress;
					lastProgressTick = Util::AwakeMs();
				}
				// None of these presents, and the first frames after them can be slow, so the stall counts from their end. A dialog holds the drawing
				// thread, and the game thread once that has to draw. A thread that waits for its crash dump can hold up both.
				if (EngineDeactivated() || CrashDump::Writing() || Util::PlayerWaitScope::Any())
					lastExcusedTick = Util::AwakeMs();
				mainWatch.Check(Util::AwakeMs(), (std::max)(lastProgressTick, lastExcusedTick));
				const auto beat = (std::max)({ lastBeat.load(std::memory_order_acquire), lastProgressTick, lastExcusedTick });
				if (lastBeat.load(std::memory_order_acquire) == 0)
					continue;
				const auto now = Util::AwakeMs();
				const auto stalledMs = now > beat ? now - beat : 0;
				if (stalledMs < kProbeMs)
					probed = false;
				else if (!probed && !IsDebuggerPresent()) {
					probed = true;
					ProbeQueues();
				}
				if (stalledMs < thresholdMs) {
					if (stalled) {
						logger::warn("[HANG] the render thread presented again; it had stopped for over {:.1f} s", static_cast<double>(thresholdMs) / 1000.0);
						stalled = false;
					}
					continue;
				}
				if (IsDebuggerPresent() || ignored.load(std::memory_order_relaxed))
					continue;
				if (stalled) {
					if (const auto minute = stalledMs / 60000; minute != lastMinuteLogged) {
						lastMinuteLogged = minute;
						logger::warn("[HANG] the render thread has still not presented after {} s", stalledMs / 1000);
						spdlog::default_logger()->flush();
					}
					continue;
				}
				stalled = true;
				lastMinuteLogged = stalledMs / 60000;
				if (reports >= kMaxReports) {
					logger::warn("[HANG] the render thread has not presented for {:.1f} s; no report ({} written this session already)", stalledMs / 1000.0,
						kMaxReports);
					continue;
				}
				++reports;
				logger::critical("[HANG] {}", Diagnostics::History::Memory::Now());
				const auto thread = renderThread.load(std::memory_order_relaxed);
				WriteFiles(fmt::format("the render thread (thread {}) has not presented for {:.1f} s", thread, stalledMs / 1000.0), thread);
			}
		}
	}

	void Start()
	{
		if (started.exchange(true))
			return;
		const auto seconds = Switches::Number("CS_HANG_WATCHDOG", kDefaultSeconds);
		thresholdMs = seconds * 1000;
		if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
			static CellAttachSink sink;
			events->AddEventSink<RE::TESCellAttachDetachEvent>(&sink);
		}
		if (!seconds)
			logger::info("[HANG] stalls are not reported (CS_HANG_WATCHDOG=0)");
		else
			logger::info("[HANG] the render thread watchdog reports a Present stall of {} s or more{}", seconds,
				CrashDump::Available() ? "" : ", in the log only: the crash dump helper is not running");
		std::thread(Watch).detach();
		watching.store(true, std::memory_order_release);
	}

	void Ignore()
	{
		ignored.store(true, std::memory_order_relaxed);
	}

	void OnPresent()
	{
		if (!watching.load(std::memory_order_acquire))
			return;
		// A loading screen presents from one of the engine's job threads, the game from its main thread.
		renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
		lastBeat.store(Util::AwakeMs(), std::memory_order_release);
	}

	void OnMainUpdate()
	{
		if (!watching.load(std::memory_order_acquire))
			return;
		if (lastMainUpdate.load(std::memory_order_relaxed) == 0)
			Diagnostics::MainThreadStacks::SetMainThread();
		lastMainUpdate.store(Util::AwakeMs(), std::memory_order_release);
	}

	void WriteReport(std::string_view a_why, std::uint32_t a_thread)
	{
		WriteFiles(a_why, a_thread);
	}
}
