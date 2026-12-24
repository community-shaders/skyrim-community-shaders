#include "HangWatchdog.h"
#include "Utils/Switches.h"

#include "CrashDump.h"
#include "Testing/Testing.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/Native/Native.h"
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <rhi_interop_vulkan.h>
#include <rhi_interop.h>
// After volk (rhi_interop_vulkan.h): DXVK's interop header includes vulkan.h only when no Vulkan header is in.
#include "DxvkExports.h"

#include <ctime>
#include <thread>

namespace HangWatchdog
{
	namespace
	{
		constexpr std::uint64_t kDefaultSeconds = 15;
		constexpr int kMaxReports = 3;
		constexpr std::uint64_t kProbeMs = 3000;  // a stall this long has its queues described, well before the report
		constexpr std::size_t kKeptReports = 6;           // older CommunityShaders-Hang-* pairs are deleted when a new one is written
		constexpr std::uint32_t kHelperTimeoutMs = 180000;  // a dump of a large process can take a while

		std::atomic<bool> started{ false };   // Start ran
		std::atomic<bool> ignored{ false };   // Ignore ran: the process is ending
		std::atomic<bool> watching{ false };  // its settings are read: the beats count
		std::atomic<std::uint64_t> lastBeat{ 0 };  // GetTickCount64 at the last Present; 0 before the first after Start
		std::atomic<std::uint32_t> renderThread{ 0 };  // the thread of the last Present
		std::uint64_t thresholdMs = kDefaultSeconds * 1000;
		std::atomic<std::uint64_t> progressEvents{ 0 };  // loading progress: cells attached, NoteProgress calls

		/** @brief Cells attaching while a load runs: progress, even when nothing presents. */
		class CellAttachSink final : public RE::BSTEventSink<RE::TESCellAttachDetachEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESCellAttachDetachEvent*, RE::BSTEventSource<RE::TESCellAttachDetachEvent>*) override
			{
				progressEvents.fetch_add(1, std::memory_order_relaxed);
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		/** @brief The progress count: shaders compiled and loading events. A change is a beat. */
		std::uint64_t Progress() { return progressEvents.load(std::memory_order_relaxed) + Testing::GetCompileProgress().done; }

#if !defined(CS_RELEASE_PROFILE)
		// CS_TEST_HANG=<seconds> (a development switch, not in Release builds): the render thread sleeps past the threshold once, that
		// long after the watch starts, to exercise the watchdog and the helper end to end.
		std::uint64_t testHangAt = 0;
#endif

		std::uint64_t ReadSeconds(const char* a_name, std::uint64_t a_default)
		{
			return Switches::Number(a_name, a_default);
		}

		std::string Stamp()
		{
			const auto t = std::time(nullptr);
			std::tm local{};
			localtime_s(&local, &t);
			char text[32]{};
			std::strftime(text, sizeof(text), "%Y%m%d-%H%M%S", &local);
			return text;
		}

		/**
		 * @brief Main::SetActive(false), which a lost foreground causes unless bAlwaysActive is on: the engine's message loop then
		 * sleeps instead of updating and drawing. The foreground alone does not tell: the game draws without it under bAlwaysActive,
		 * and a loading screen draws on the serving thread either way.
		 */
		bool EngineDeactivated()
		{
			const auto* main = RE::Main::GetSingleton();
			return main && !main->GetRuntimeData().gameActive;
		}

		/** @brief Deletes all but the newest kKeptReports hang reports beside the log. */
		void PruneReports(const std::filesystem::path& a_dir)
		{
			std::vector<std::filesystem::directory_entry> reports;
			std::error_code error;
			for (const auto& entry : std::filesystem::directory_iterator(a_dir, error))
				if (entry.is_regular_file() && entry.path().filename().string().starts_with("CommunityShaders-Hang-"))
					reports.push_back(entry);
			std::ranges::sort(reports, [](const auto& a, const auto& b) { return a.path().filename() > b.path().filename(); });
			// Two files a report: the .dmp and the .txt.
			for (std::size_t i = kKeptReports * 2; i < reports.size(); ++i)
				std::filesystem::remove(reports[i].path(), error);
		}

		std::string ModuleOffset(const void* a_address)
		{
			HMODULE module = nullptr;
			if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(a_address), &module))
				return fmt::format("{}", a_address);
			char path[MAX_PATH]{};
			GetModuleFileNameA(module, path, MAX_PATH);
			return fmt::format("{}+{:#x}", std::filesystem::path(path).filename().string(), reinterpret_cast<std::uintptr_t>(a_address) - reinterpret_cast<std::uintptr_t>(module));
		}

		/**
		 * @brief With DXVK_VIEW_TRACE=1: logs the views freed while the stuck thread's registers point into them, with the stacks that
		 * released and destroyed them. A thread spinning on a freed view's lock names who freed the view.
		 */
		void LogFreedViews(std::uint32_t a_thread)
		{
			const auto find = DxvkExports::Get().findDestroyedView;
			if (!find)
				return;
			const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, a_thread);
			if (!thread)
				return;
			CONTEXT context{};
			context.ContextFlags = CONTEXT_INTEGER | CONTEXT_CONTROL;
			bool read = false;
			if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
				read = GetThreadContext(thread, &context) != FALSE;
				ResumeThread(thread);
			}
			CloseHandle(thread);
			if (!read)
				return;
			// The registers, then the stack: a thread that sleeps in a spin keeps its caller's registers saved on the stack.
			std::vector<std::pair<std::string, std::uintptr_t>> values = { { "rax", context.Rax }, { "rbx", context.Rbx }, { "rcx", context.Rcx },
				{ "rdx", context.Rdx }, { "rsi", context.Rsi }, { "rdi", context.Rdi }, { "rbp", context.Rbp }, { "r8", context.R8 }, { "r9", context.R9 },
				{ "r10", context.R10 }, { "r11", context.R11 }, { "r12", context.R12 }, { "r13", context.R13 }, { "r14", context.R14 }, { "r15", context.R15 } };
			MEMORY_BASIC_INFORMATION region{};
			if (VirtualQuery(reinterpret_cast<const void*>(context.Rsp), &region, sizeof(region)) && region.State == MEM_COMMIT) {
				const auto end = (std::min)(reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize, static_cast<std::uintptr_t>(context.Rsp) + 0x10000);
				for (auto at = static_cast<std::uintptr_t>(context.Rsp) & ~std::uintptr_t(7); at + 8 <= end; at += 8)
					values.emplace_back(fmt::format("[rsp+{:#x}]", at - context.Rsp), *reinterpret_cast<const std::uintptr_t*>(at));
			}
			std::unordered_set<std::uintptr_t> reported;
			for (const auto& [name, value] : values) {
				DxvkDestroyedView entries[4]{};
				const auto count = find(value, entries, 4);
				for (std::uint32_t i = 0; i < count; ++i) {
					const auto& e = entries[i];
					if (!reported.insert(e.view ^ (std::uintptr_t(e.kind) << 63)).second)
						continue;
					std::string stack;
					for (std::uint32_t f = 0; f < e.frameCount && f < 24; ++f)
						stack += fmt::format("\n    {}", ModuleOffset(e.frames[f]));
					logger::critical("[HANG] {} = {:#x} is in a freed view {:#x} (stream state {:#x}); its {} on thread {}, {} ms ago:{}", name, value, e.view, e.stream,
						e.kind ? "destruction" : "last public Release", e.thread, GetTickCount64() - e.tick, stack);
				}
			}
			if (reported.empty())
				logger::info("[HANG] no register or stack value of the stuck thread points into a recently freed shader resource view");
		}

		/** @brief A thread's name and whether it still runs, for a report. Windows reuses ids, so a dead owner's id can name another thread. */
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
		 * @brief Logs who holds the engine's global spin locks that cell changes and activation take. The minidump leaves out the game's
		 * globals, and a waiter's stack shows only that it waits. An owner whose stack is in none of the lock's functions left it locked.
		 */
		void LogEngineLocks()
		{
			struct EngineLock
			{
				const char* name;
				REL::RelocationID id;
			};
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

		/** @brief The report itself: the state logs, then every thread's stack and a minidump. a_thread (0 for none) is written first. */
		void WriteFiles(std::string_view a_why, std::uint32_t a_thread)
		{
			const auto dir = logger::log_directory();
			if (!dir)
				return;
			const auto base = *dir / ("CommunityShaders-Hang-" + Stamp());
			const auto text = std::filesystem::path(base).concat(".txt"), dump = std::filesystem::path(base).concat(".dmp");
			const auto thread = a_thread;
			logger::critical("[HANG] {}; writing every thread's stack to {}", a_why, text.filename().string());
			if (thread)
				LogFreedViews(thread);
			LogEngineLocks();
			// The render graph host's runs in flight and what each waits for (read racily): a stall waiting on the GPU names its points.
			if (auto* host = RenderGraphRuntime::Get().Host())
				logger::critical("[HANG] render graph host state: {}", host->DescribeAsyncState());
			// The order of the graph's work in DXVK's stream and on the compute and copy queues: a GPU wait cycle shows here.
			if (RenderGraphRuntime::Get().Host())
				logger::critical("[HANG] render graph stream order: {}", RenderGraphRuntime::Get().DescribeStreamOrder());
			// BasicRHI's crash markers (DXVK_DEBUG=hang, on native and DXVK's adopted device alike): each command
			// list's last begun and finished marker. A begun marker is written at the top of the pipe, so a list "in flight" at a
			// pass's begin can still be draining the pass before it (Radeon GPU Detective tells the two apart). No lines on D3D12
			// (its timeline dump below logs them) or with the markers off.
			if (auto* host = RenderGraphRuntime::Get().Host()) {
				const auto lines = rhi::vulkan::DumpCrashDiagnostics(host->Device(), false);
				logger::critical("[HANG] render graph crash markers: {} lines logged above", lines);
				// D3D12: each timeline's recent signals and waits. A queue stuck on a GPU wait shows a wait past its timeline's completed value.
				if (const auto timelines = rhi::dx12::DumpTimelineHistories(host->Device()))
					logger::critical("[HANG] D3D12 timelines: {} logged above (a wait whose value is past its timeline's completed one blocks its queue)", timelines);
			}
			spdlog::default_logger()->flush();
			PruneReports(*dir);
			const auto begin = GetTickCount64();
			std::uint32_t error = 0;
			switch (CrashDump::RequestHangDump(thread, dump, text, kHelperTimeoutMs, error)) {
			case CrashDump::HangDumpResult::Written:
				logger::critical("[HANG] wrote {} and {} in {:.1f} s", text.filename().string(), dump.filename().string(), (GetTickCount64() - begin) / 1000.0);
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
			}
			spdlog::default_logger()->flush();
		}

		/**
		 * @brief Early in a stall, before the report: each D3D12 queue's first unfinished submission and the fences it waits for. A
		 * queue held although every fence it waits for has passed its value is held by something outside these fences, or lost its
		 * wake-up. With CS_HANG_FENCE_KICK=1 those fences are signalled again from the CPU at the value they hold, and the queues are
		 * described again a second later: a queue that moved had lost its wake-up. The swap chain's present counts are logged
		 * beside them: counts that stay frozen while presents are queued mean presentation holds the frames.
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
			logger::warn("[HANG] presentation: {}", RenderGraph::Engine::Native::DescribePresentation());
			if (!Switches::On("CS_HANG_FENCE_KICK"))
				return;
			logger::warn("[HANG] fence kick: {}", rhi::dx12::DescribeStalledQueues(host->Device(), true));
			std::this_thread::sleep_for(std::chrono::seconds(1));
			logger::warn("[HANG] fence kick, a second later: {}", rhi::dx12::DescribeStalledQueues(host->Device(), false));
			logger::warn("[HANG] presentation, a second later: {}", RenderGraph::Engine::Native::DescribePresentation());
			spdlog::default_logger()->flush();
		}

		void Report(std::uint64_t a_stalledMs)
		{
			const auto thread = renderThread.load(std::memory_order_relaxed);
			WriteFiles(fmt::format("the render thread (thread {}) has not presented for {:.1f} s", thread, a_stalledMs / 1000.0), thread);
		}

		void Watch()
		{
			SetThreadDescription(GetCurrentThread(), L"CS hang watchdog");
			int reports = 0;
			bool probed = false;  // the current stall's queues were described
			bool stalled = false;  // the current stall was reported (or found, past the report limit)
			std::uint64_t lastMinuteLogged = 0;
			std::uint64_t lastProgress = Progress(), lastProgressTick = 0, lastDeactivatedTick = 0;
			for (;;) {
				std::this_thread::sleep_for(std::chrono::seconds(1));
				// Shader compiles and loading progress count as beats: a cold shader cache or a long load is not a hang. A load that
				// makes no progress and does not present still is.
				if (const auto progress = Progress(); progress != lastProgress) {
					lastProgress = progress;
					lastProgressTick = GetTickCount64();
				}
				// A deactivated game is not expected to present, and its first frames back can be slow: the stall counts from when
				// it is active again.
				if (EngineDeactivated())
					lastDeactivatedTick = GetTickCount64();
				const auto beat = (std::max)({ lastBeat.load(std::memory_order_acquire), lastProgressTick, lastDeactivatedTick });
				if (lastBeat.load(std::memory_order_acquire) == 0)
					continue;
				const auto now = GetTickCount64();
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
					// Still stuck: one line a minute, so the log shows how long.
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
				Report(stalledMs);
				// A test run ends here with the outcome hang.
				Testing::ReportHang(stalledMs / 1000.0);
			}
		}
	}

	void Start()
	{
		if (started.exchange(true))
			return;
		const auto seconds = ReadSeconds("CS_HANG_WATCHDOG", kDefaultSeconds);
		if (seconds == 0) {
			logger::info("[HANG] the render thread watchdog is off (CS_HANG_WATCHDOG=0)");
			return;
		}
		if (!CrashDump::Available()) {
			logger::warn("[HANG] the render thread watchdog is off: the crash dump helper is not running");
			return;
		}
		thresholdMs = seconds * 1000;
		if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
			static CellAttachSink sink;
			events->AddEventSink<RE::TESCellAttachDetachEvent>(&sink);
		}
		logger::info("[HANG] the render thread watchdog reports a Present stall of {} s or more", seconds);
#if !defined(CS_RELEASE_PROFILE)
		testHangAt = ReadSeconds("CS_TEST_HANG", 0);
		if (testHangAt)
			logger::warn("[HANG] CS_TEST_HANG: the render thread stalls for {} s, {} s after the watch starts", seconds + 10, testHangAt);
#endif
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
		const auto now = GetTickCount64();
#if !defined(CS_RELEASE_PROFILE)
		if (lastBeat.load(std::memory_order_relaxed) == 0 && testHangAt)
			testHangAt = now + testHangAt * 1000;
#endif
		// Every beat: a loading screen presents from one of the engine's job threads, the game from its main thread.
		renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
		lastBeat.store(now, std::memory_order_release);
#if !defined(CS_RELEASE_PROFILE)
		if (testHangAt && now >= testHangAt) {
			testHangAt = 0;
			logger::warn("[HANG] CS_TEST_HANG: the render thread sleeps now");
			std::this_thread::sleep_for(std::chrono::milliseconds(thresholdMs + 10000));
		}
#endif
	}

	void WriteReport(std::string_view a_why, std::uint32_t a_thread)
	{
		WriteFiles(a_why, a_thread);
	}
}
