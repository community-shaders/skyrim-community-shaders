#include "CrashDump.h"
#include "CrashDumpShared.h"
#include "HangWatchdog.h"
#include "I18n/I18n.h"
#include "Utils/CppException.h"
#include "Utils/FileSystem.h"
#include "Utils/Modules.h"

// The dumps are written out of process: MiniDumpWriteDump suspends every other thread, then allocates and takes loader locks. In here
// a thread suspended with the heap's lock would hang the game in the dump. The crash handler puts the faulting thread and its exception
// pointers into a shared section (CrashDumpShared.h), signals the helper and waits.

#include <array>
#include <csignal>
#include <cstring>
#include <mutex>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace CrashDump
{
	namespace
	{
		struct Helper
		{
			HANDLE request = nullptr;
			HANDLE done = nullptr;
			HANDLE process = nullptr;
			Shared* shared = nullptr;
		};
		Helper helper;

		// A hang request in flight. The crash path sets dumpingThread before it reads this, and the hang path the other way around, all in one
		// order, so at least one of them sees the other.
		std::atomic<bool> hangBusy{ false };
		std::mutex hangMutex;

		constexpr DWORD kCrashDumpWaitMs = 120000;
		// A hang request gives the section back by then, unless its thread died.
		constexpr DWORD kHangEndsMs = kHangDumpWaitMs + 5000;

		// A game or driver that probes memory in a loop would flood the log.
		constexpr std::uint32_t kFirstChanceLogLimit = 16;

		// The thread whose unhandled exception is being handled, 0 for none. Another thread's waits for it.
		std::atomic<DWORD> crashingThread{ 0 };
		constexpr DWORD kOtherCrashWaitMs = 60000;

		// The session's first-chance dump (DumpsAtFirstChance): asked for once. The thread and address of its fault, unless it could not be written.
		std::atomic<bool> firstChanceDumped{ false };
		std::atomic<DWORD> firstChanceThread{ 0 };
		std::atomic<const void*> firstChanceAddress{ nullptr };

		// Set by the first unhandled exception, until a filter has its thread go on. Others meanwhile only go on to the other filters.
		std::atomic<bool> unhandledReported{ false };

		// The thread whose crash dump is being written, 0 for none: another's waits for it.
		std::atomic<DWORD> dumpingThread{ 0 };

		void(__cdecl* previousAbort)(int) = SIG_DFL;

		LPTOP_LEVEL_EXCEPTION_FILTER previousFilter = nullptr;

		// The filter that had replaced ours by KeepFilter. It may chain to ours, which then goes on to previousFilter.
		std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> laterFilter{ nullptr };

		bool IsFault(DWORD a_code)
		{
			return a_code == EXCEPTION_ACCESS_VIOLATION || a_code == EXCEPTION_ILLEGAL_INSTRUCTION || a_code == EXCEPTION_STACK_OVERFLOW ||
			       a_code == EXCEPTION_INT_DIVIDE_BY_ZERO;
		}

		/**
		 * @brief Whether a fault at this address is dumped at first chance, since the unhandled filter often never comes for it. In ntdll it is
		 * almost always a corrupt heap, which ends in a fail-fast. Engine Fixes routes the game's heap to its tbbmalloc, where a crash logger's
		 * filter then often faults or hangs itself. DXVK is another plugin's. We know of none with a __try that expects the fault; a wrong guess
		 * costs a pause and a dump.
		 */
		bool DumpsAtFirstChance(const void* a_address)
		{
			const HMODULE module = Util::ModuleAt(a_address);
			return module && (module == GetModuleHandleA("dxvk_d3d11.dll") || module == GetModuleHandleA("dxvk_dxgi.dll") || module == GetModuleHandleA("ntdll.dll") ||
								 module == GetModuleHandleA("EngineFixes.dll") || module == GetModuleHandleA("tbbmalloc.dll"));
		}

		/** @brief Whether the stack has functions of both NVIDIA's Vulkan driver and DXGI. Called in GuardedWalk. */
		__declspec(noinline) bool WalkPresentStack(const CONTEXT& a_context)
		{
			CONTEXT walk = a_context;
			bool driver = false, dxgi = false;
			for (int frame = 0; frame < 96 && walk.Rip && !(driver && dxgi); ++frame) {
				// A hook's trampoline is in no module, and a wrapper's dxgi.dll counts like Windows' own.
				HMODULE module = nullptr;
				char path[MAX_PATH]{};
				if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(walk.Rip), &module) &&
					GetModuleFileNameA(module, path, MAX_PATH)) {
					const char* slash = std::strrchr(path, '\\');
					const char* file = slash ? slash + 1 : path;
					driver = driver || _stricmp(file, "nvoglv64.dll") == 0;
					dxgi = dxgi || _stricmp(file, "dxgi.dll") == 0;
				}
				StepOut(walk);
			}
			return driver && dxgi;
		}

		// This thread is in GuardedWalk: OnFirstChance leaves its faults alone.
		thread_local bool t_walking = false;

		/** @brief Whether the fault is in a present that NVIDIA's Vulkan driver makes through DXGI. A broken stack counts as no. */
		bool InDriverPresent(const CONTEXT& a_context)
		{
			struct Walk
			{
				const CONTEXT& context;
				bool found;
			} walk{ a_context, false };
			const bool whole = GuardedWalk([](void* a_data) {
				auto& data = *static_cast<Walk*>(a_data);
				data.found = WalkPresentStack(data.context);
			},
				&walk);
			return whole && walk.found;
		}

		// For faults in this DLL.
		constexpr std::uint32_t kStackLimit = 8;
		constexpr std::size_t kStackFrames = 24;

		struct StackFrame
		{
			std::uintptr_t base = 0;    // of the image, 0 outside every image (a hook's trampoline)
			std::uintptr_t offset = 0;  // from base
			char module[32]{};
		};
		struct FaultStack
		{
			const CONTEXT* context = nullptr;
			std::array<StackFrame, kStackFrames> frames;
			std::size_t count = 0;
		};

		/** @brief The base of the image a_address is in, or 0. Not from the loader, whose lock another thread may hold. */
		std::uintptr_t ImageOf(std::uintptr_t a_address)
		{
			MEMORY_BASIC_INFORMATION info{};
			if (!VirtualQuery(reinterpret_cast<LPCVOID>(a_address), &info, sizeof(info)) || info.State != MEM_COMMIT || info.Type != MEM_IMAGE)
				return 0;
			return reinterpret_cast<std::uintptr_t>(info.AllocationBase);
		}

		/** @brief An image's name from its own export table, if it has one. */
		void NameImage(std::uintptr_t a_base, char (&a_out)[32])
		{
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(a_base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(a_base + dos->e_lfanew);
			const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
			if (!directory.VirtualAddress || !directory.Size)
				return;
			const auto* name = reinterpret_cast<const char*>(a_base + reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(a_base + directory.VirtualAddress)->Name);
			for (std::size_t at = 0; at + 1 < sizeof(a_out) && name[at] > ' ' && name[at] <= '~'; ++at)
				a_out[at] = name[at];
		}

		/** @brief Called in GuardedWalk: the faulting thread's frames, the fault's own first. No allocation and no loader call. */
		void WalkFaultStack(void* a_data)
		{
			auto& stack = *static_cast<FaultStack*>(a_data);
			CONTEXT walk = *stack.context;
			while (walk.Rip && stack.count < stack.frames.size()) {
				auto& frame = stack.frames[stack.count];
				frame.base = ImageOf(walk.Rip);
				frame.offset = walk.Rip - frame.base;
				++stack.count;
				if (frame.base)
					NameImage(frame.base, frame.module);
				StepOut(walk);
			}
		}

		/** @brief The callers of a fault in this DLL as module+offset. Allocates nothing: the lines fit the logger's own buffer. */
		void LogFaultStack(const EXCEPTION_POINTERS& a_exception)
		{
			const auto self = reinterpret_cast<std::uintptr_t>(&__ImageBase);
			if (!a_exception.ContextRecord || ImageOf(reinterpret_cast<std::uintptr_t>(a_exception.ExceptionRecord->ExceptionAddress)) != self)
				return;
			static std::atomic<std::uint32_t> logged{ 0 };
			if (logged.fetch_add(1, std::memory_order_relaxed) >= kStackLimit)
				return;
			FaultStack stack{ .context = a_exception.ContextRecord };
			(void)GuardedWalk(&WalkFaultStack, &stack);
			const auto game = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
			constexpr std::size_t kPerLine = 3;
			for (std::size_t first = 0; first < stack.count; first += kPerLine) {
				char line[192];
				char* to = line;
				const auto room = [&] { return static_cast<std::size_t>(std::end(line) - to); };
				to = fmt::format_to_n(to, room(), "[CRASH] stack {}:", first).out;
				for (std::size_t at = first; at < (std::min)(first + kPerLine, stack.count); ++at) {
					const auto& frame = stack.frames[at];
					const char* const name = frame.base == game ? "game" : static_cast<const char*>(frame.module);
					if (*name)
						to = fmt::format_to_n(to, room(), " {}+{:#x}", name, frame.offset).out;
					else
						to = fmt::format_to_n(to, room(), " {:#x}+{:#x}", frame.base, frame.offset).out;
				}
				spdlog::default_logger_raw()->log(spdlog::level::warn, spdlog::string_view_t(line, static_cast<std::size_t>(to - line)));
			}
		}

		/**
		 * @brief What a player can try when the driver's present faults, where other programs hook in. At first chance, because the first
		 * presents come before KeepFilter: a crash logger's filter may take such a crash without calling OnUnhandled.
		 */
		void LogPresentAdvice(const EXCEPTION_POINTERS& a_exception)
		{
			static std::atomic<bool> logged{ false };
			if (!a_exception.ContextRecord || !GetModuleHandleW(L"nvoglv64.dll") || !InDriverPresent(*a_exception.ContextRecord) || logged.exchange(true))
				return;
			logger::warn("[CRASH] the fault is in a present of NVIDIA's driver, which goes through DXGI. {}",
				T("ui.crash.nvidia_present",
					"Crashes like this come from other programs that hook DirectX. If Skyrim closed here, these are worth trying, one at a time:\n"
					"- If the game folder has a dxgi.dll (frame generation mods and similar tools add one), rename it.\n"
					"- Turn off overlays, such as those of Steam, Discord and RivaTuner.\n"
					"- In the NVIDIA Control Panel, set \"Vulkan/OpenGL present method\" to \"Prefer native\".\n"
					"- Use DirectX 12: in Data\\Shaders\\Features\\GraphicsAPI.ini, remove the semicolon before \"Mode = d3d12\"."));
		}

		std::string Describe(const EXCEPTION_RECORD& a_record)
		{
			const auto* address = a_record.ExceptionAddress;
			// ExceptionInformation[0] of an access violation: 0 read, 1 write, 8 execute.
			std::string access;
			if (a_record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && a_record.NumberParameters >= 2) {
				const auto kind = a_record.ExceptionInformation[0];
				const char* verb = "reading";
				if (kind == 8)
					verb = "executing";
				else if (kind == 1)
					verb = "writing";
				access = fmt::format(", {} {:#x}", verb, a_record.ExceptionInformation[1]);
			}
			return fmt::format("{:#x} at {} ({}{}) on thread {}", a_record.ExceptionCode, fmt::ptr(address), Util::ModuleOffset(address), access,
				GetCurrentThreadId());
		}

		/** @brief A C++ exception's type and message. Empty for any other. */
		std::string DescribeCpp(const EXCEPTION_RECORD& a_record)
		{
			if (a_record.ExceptionCode != Util::CppException::kCode)
				return {};
			struct Reading
			{
				const EXCEPTION_RECORD& record;
				Util::CppException::Text text;
			} reading{ a_record, {} };
			const bool whole = GuardedWalk([](void* a_data) {
				auto& data = *static_cast<Reading*>(a_data);
				Util::CppException::Describe(data.record, data.text);
			},
				&reading);
			if (!whole)
				return ". A C++ exception whose message can't be read";
			return fmt::format(". C++ exception {}: {}", reading.text.type, *reading.text.what ? reading.text.what : "it has no message");
		}

		bool WriteCrashDump(EXCEPTION_POINTERS* a_exception);

		/** @brief Runs before the frame handlers of the code that raised the exception, which may still catch it (a driver's probe, a __try). */
		LONG CALLBACK OnFirstChance(EXCEPTION_POINTERS* a_exception)
		{
			if (!a_exception || !a_exception->ExceptionRecord || t_walking)
				return EXCEPTION_CONTINUE_SEARCH;
			const DWORD code = a_exception->ExceptionRecord->ExceptionCode;
			// A stack overflow has no stack left to format a line on; the unhandled path dumps it.
			if (!IsFault(code) || code == EXCEPTION_STACK_OVERFLOW)
				return EXCEPTION_CONTINUE_SEARCH;

			// The dump comes before any line: a line allocates, and the heap may be corrupt.
			if (helper.shared && !firstChanceDumped.load(std::memory_order_acquire) && !unhandledReported.load(std::memory_order_acquire) &&
				DumpsAtFirstChance(a_exception->ExceptionRecord->ExceptionAddress) && !firstChanceDumped.exchange(true)) {
				if (WriteCrashDump(a_exception)) {
					firstChanceAddress.store(a_exception->ExceptionRecord->ExceptionAddress, std::memory_order_relaxed);
					firstChanceThread.store(GetCurrentThreadId(), std::memory_order_release);
				}
			}

			static std::atomic<std::uint32_t> logged{ 0 };
			const auto index = logged.fetch_add(1, std::memory_order_relaxed);
			if (index >= kFirstChanceLogLimit)
				return EXCEPTION_CONTINUE_SEARCH;
			logger::warn("[CRASH] first-chance exception {}; a handler may still catch it{}", Describe(*a_exception->ExceptionRecord),
				index + 1 == kFirstChanceLogLimit ? " (later first-chance faults are not logged)" : "");
			spdlog::default_logger()->flush();
			LogFaultStack(*a_exception);
			LogPresentAdvice(*a_exception);
			spdlog::default_logger()->flush();
			return EXCEPTION_CONTINUE_SEARCH;
		}

		/** @brief Signals the section's request and waits for its answer or the helper's end. A late answer to an earlier request is passed over. */
		bool Ask(DWORD a_timeoutMs)
		{
			const auto number = ++helper.shared->request;
			ResetEvent(helper.done);
			SetEvent(helper.request);
			const auto end = GetTickCount64() + a_timeoutMs;
			const HANDLE either[]{ helper.done, helper.process };
			for (auto now = GetTickCount64(); now < end; now = GetTickCount64()) {
				if (WaitForMultipleObjects(2, either, FALSE, static_cast<DWORD>(end - now)) != WAIT_OBJECT_0)
					return false;
				ResetEvent(helper.done);
				if (helper.shared->answered == number)
					return true;
			}
			return false;
		}

		/** @brief Calls nothing that needs much stack before the request. False when the helper could not write the dump, so that another try may help. */
		bool WriteCrashDump(EXCEPTION_POINTERS* a_exception)
		{
			// Another thread's crash dump may hold the section, or a hang dump.
			const DWORD self = GetCurrentThreadId();
			DWORD none = 0;
			for (DWORD waited = 0; !dumpingThread.compare_exchange_strong(none, self) && none != self && waited < kHangEndsMs + kCrashDumpWaitMs; waited += 50) {
				Sleep(50);
				none = 0;
			}
			for (DWORD waited = 0; hangBusy.load() && waited < kHangEndsMs; waited += 50)
				Sleep(50);
			helper.shared->threadId = self;
			helper.shared->kind = RequestKind::kCrash;
			helper.shared->exceptionPointers = reinterpret_cast<std::uintptr_t>(a_exception);
			const bool answered = Ask(kCrashDumpWaitMs);
			const auto written = helper.shared->written;
			const auto bytes = helper.shared->bytes;
			const auto error = helper.shared->error;
			dumpingThread.store(0);
			if (!answered && WaitForSingleObject(helper.process, 0) == WAIT_OBJECT_0)
				logger::critical("[CRASH] no crash dump: another program ended the crash dump helper");
			else if (!answered)
				logger::critical("[CRASH] the crash dump helper did not answer within {} s", kCrashDumpWaitMs / 1000);
			else if (written)
				logger::critical("[CRASH] wrote CommunityShaders.dmp ({} KB)", bytes / 1024);
			else
				logger::critical("[CRASH] CommunityShaders.dmp could not be written (error {})", error);
			spdlog::default_logger()->flush();
			return !answered || written;
		}

		/** @brief No frame handler took the exception, so the process is ending. */
		LONG WINAPI OnUnhandled(EXCEPTION_POINTERS* a_exception)
		{
			// A corrupt heap often faults two threads close together. Going on would end the process under the first one's dump and crash log.
			// The dump's own wait is bounded, so only the time outside it counts.
			const DWORD self = GetCurrentThreadId();
			bool outermost = false;  // not called by a filter that this function passed the exception on to
			for (DWORD waited = 0; waited < kOtherCrashWaitMs; waited += dumpingThread.load() ? 0 : 50) {
				DWORD first = 0;
				outermost = crashingThread.compare_exchange_strong(first, self);
				if (outermost || first == self)
					break;
				Sleep(50);
			}
			// The frames stop because of the crash, so they are not a hang. Every other call is under or beside an outermost one, which has said so.
			if (outermost)
				HangWatchdog::Ignore();
			if (a_exception && a_exception->ExceptionRecord && !unhandledReported.exchange(true)) {
				const auto& record = *a_exception->ExceptionRecord;
				const bool overflow = record.ExceptionCode == EXCEPTION_STACK_OVERFLOW;
				// The dump before any line: the heap may be corrupt or the stack used up. A fault dumped at first chance has its dump, unless that one
				// was caught and this is another.
				const bool dumped = firstChanceThread.load(std::memory_order_acquire) == self && firstChanceAddress.load(std::memory_order_relaxed) == record.ExceptionAddress;
				if (helper.shared && !dumped)
					WriteCrashDump(a_exception);
				if (overflow)
					logger::critical("[CRASH] unhandled stack overflow on thread {}", self);
				else
					logger::critical("[CRASH] unhandled exception {}{}{}", Describe(record), DescribeCpp(record), helper.shared ? "" : ". No dump: the helper is not running");
				spdlog::default_logger()->flush();
			}
			static std::atomic<bool> passedOn{ false };
			LONG result = EXCEPTION_CONTINUE_SEARCH;
			if (const auto later = laterFilter.load(std::memory_order_acquire); later && !passedOn.exchange(true))
				result = later(a_exception);
			else if (previousFilter)
				result = previousFilter(a_exception);
			// A filter has the thread go on, so the process lives and the next crash is handled like the first.
			if (result == EXCEPTION_CONTINUE_EXECUTION && outermost) {
				passedOn.store(false);
				unhandledReported.store(false);
				HangWatchdog::Ignore(false);
				crashingThread.store(0);
			}
			return result;
		}

		/** @brief abort, std::terminate and a pure virtual call end by fail-fast, with no unhandled filter. */
		void __cdecl OnAbort(int a_signal)
		{
			CONTEXT context{};
			RtlCaptureContext(&context);
			EXCEPTION_RECORD record{};
			record.ExceptionCode = static_cast<DWORD>(STATUS_FATAL_APP_EXIT);
			record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
			record.ExceptionAddress = _ReturnAddress();
			EXCEPTION_POINTERS pointers{ &record, &context };
			OnUnhandled(&pointers);
			if (previousAbort != SIG_DFL && previousAbort != SIG_IGN && previousAbort != SIG_ERR)
				previousAbort(a_signal);
		}

		void StartHelper()
		{
			const auto beside = [](HMODULE a_module, const wchar_t* a_file) { return std::filesystem::path{ Util::ModulePath(a_module) }.parent_path() / a_file; };
			const auto exe = beside(reinterpret_cast<HMODULE>(&__ImageBase), L"CommunityShadersCrashDump.exe");
			const auto dump = beside(GetModuleHandleW(nullptr), L"CommunityShaders.dmp");
			if (!std::filesystem::exists(exe)) {
				logger::warn("[CRASH] {} is missing: crashes and hangs write no dump", Util::PathHelpers::ToUtf8(exe));
				return;
			}

			SECURITY_ATTRIBUTES inherit{ sizeof(inherit), nullptr, TRUE };
			winrt::handle process;
			DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), process.put(),
				PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE | SYNCHRONIZE, TRUE, 0);
			winrt::handle request{ CreateEventW(&inherit, TRUE, FALSE, nullptr) };
			winrt::handle done{ CreateEventW(&inherit, TRUE, FALSE, nullptr) };
			winrt::handle section{ CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, sizeof(Shared), nullptr) };
			auto* shared = section ? static_cast<Shared*>(MapViewOfFile(section.get(), FILE_MAP_WRITE, 0, 0, sizeof(Shared))) : nullptr;
			if (!process || !request || !done || !shared) {
				logger::warn("[CRASH] the crash dump helper's handles could not be made (error {}): crashes and hangs write no dump", GetLastError());
				return;
			}

			// The helper inherits only these, not every inheritable handle of the game.
			HANDLE inherited[4]{ process.get(), request.get(), done.get(), section.get() };
			SIZE_T attributeBytes = 0;
			InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
			std::vector<std::byte> attributeStorage(attributeBytes);
			auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeStorage.data());
			InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes);
			UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr);
			STARTUPINFOEXW startup{};
			startup.StartupInfo.cb = sizeof(startup);
			startup.lpAttributeList = attributes;
			std::wstring command = std::format(L"\"{}\" {} {} {} {} \"{}\"", exe.wstring(),
				reinterpret_cast<std::uintptr_t>(process.get()), reinterpret_cast<std::uintptr_t>(request.get()), reinterpret_cast<std::uintptr_t>(done.get()),
				reinterpret_cast<std::uintptr_t>(section.get()), dump.wstring());
			PROCESS_INFORMATION info{};
			const BOOL started = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
				CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &info);
			const DWORD startError = GetLastError();
			DeleteProcThreadAttributeList(attributes);
			if (!started) {
				UnmapViewOfFile(shared);
				logger::warn("[CRASH] {} could not be started (error {}): crashes and hangs write no dump", Util::PathHelpers::ToUtf8(exe), startError);
				return;
			}
			CloseHandle(info.hThread);
			// A program that another plugin starts with inherited handles must not get these: it would keep the game's process object alive.
			SetHandleInformation(request.get(), HANDLE_FLAG_INHERIT, 0);
			SetHandleInformation(done.get(), HANDLE_FLAG_INHERIT, 0);
			helper = { request.detach(), done.detach(), info.hProcess, shared };
			logger::info("[CRASH] crash dumps are written by {} (pid {}) to {}", exe.filename().string(), info.dwProcessId, Util::PathHelpers::ToUtf8(dump));
		}

		void CopyPath(wchar_t (&a_to)[1024], const std::filesystem::path& a_from)
		{
			wcsncpy_s(a_to, a_from.c_str(), _TRUNCATE);
		}
	}

	void Start()
	{
		StartHelper();
		AddVectoredExceptionHandler(1, &OnFirstChance);
		previousFilter = SetUnhandledExceptionFilter(&OnUnhandled);
		previousAbort = std::signal(SIGABRT, &OnAbort);
	}

	void KeepFilter()
	{
		const auto current = SetUnhandledExceptionFilter(&OnUnhandled);
		if (current == &OnUnhandled)
			return;
		laterFilter.store(current, std::memory_order_release);
		logger::info("[CRASH] {} had replaced the crash handler; it is installed again and runs first",
			current ? Util::ModuleOffset(reinterpret_cast<const void*>(current)) : "something");
	}

	void StepOut(CONTEXT& a_context)
	{
		DWORD64 base = 0;
		if (auto* function = RtlLookupFunctionEntry(a_context.Rip, &base, nullptr)) {
			void* handlerData = nullptr;
			DWORD64 establisher = 0;
			RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, a_context.Rip, function, &a_context, &handlerData, &establisher, nullptr);
		} else {
			a_context.Rip = *reinterpret_cast<const volatile DWORD64*>(a_context.Rsp);
			a_context.Rsp += sizeof(DWORD64);
		}
	}

	__declspec(noinline) bool GuardedWalk(void (*a_walk)(void*), void* a_data)
	{
		bool whole = true;
		t_walking = true;
		__try {
			a_walk(a_data);
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			whole = false;
		}
		t_walking = false;
		return whole;
	}

	bool Available() { return helper.shared != nullptr; }

	bool Writing() { return dumpingThread.load() != 0; }

	HangDumpResult RequestHangDump(std::uint32_t a_threadId, const std::filesystem::path& a_dump, const std::filesystem::path& a_text, std::uint32_t& a_error)
	{
		a_error = 0;
		if (!helper.shared)
			return HangDumpResult::NoHelper;
		std::lock_guard lock(hangMutex);
		hangBusy.store(true);
		if (dumpingThread.load()) {
			hangBusy.store(false);
			return HangDumpResult::Crashing;
		}
		helper.shared->threadId = a_threadId;
		helper.shared->kind = RequestKind::kHang;
		helper.shared->exceptionPointers = 0;
		CopyPath(helper.shared->dumpPath, a_dump);
		CopyPath(helper.shared->textPath, a_text);
		const bool answered = Ask(kHangDumpWaitMs);
		// Read before the section is given back: a crash that waits for it fills it again at once.
		const bool written = helper.shared->written;
		const auto error = helper.shared->error;
		hangBusy.store(false);
		if (!answered)
			return HangDumpResult::NoAnswer;
		if (written)
			return HangDumpResult::Written;
		a_error = error;
		return HangDumpResult::Failed;
	}
}
