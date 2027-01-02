// CommunityShadersCrashDump: writes Community Shaders' crash and hang dumps from outside the game.
//
// The plugin starts it at load (src/CrashDump.cpp) with inherited handles. A request in the shared section is a crash (the filter
// waits while a minidump is written) or a hang found by src/HangWatchdog.cpp (every thread's stack as text, then a minidump).
//
// It is a process of its own because MiniDumpWriteDump suspends every thread and then allocates and takes loader locks: inside
// the game, a thread suspended while it holds the process heap's lock would deadlock it.
//
// Usage: CommunityShadersCrashDump.exe <process> <request event> <done event> <section> <crash dump path> (handles in decimal).

#include <Windows.h>

#include <DbgHelp.h>
#include <TlHelp32.h>

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#include "../../src/CrashDumpShared.h"

namespace
{
	using CrashDump::RequestKind;
	using CrashDump::Shared;

	constexpr int kMaxFrames = 96;

	HANDLE HandleArg(const wchar_t* a_text)
	{
		return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::wcstoull(a_text, nullptr, 10)));
	}

	/**
	 * @brief Leaves out memory that can't be read. A stack word that points into a driver's mapping or a guard page would otherwise
	 * fail the whole dump.
	 */
	BOOL CALLBACK DumpCallback(PVOID, const PMINIDUMP_CALLBACK_INPUT a_input, PMINIDUMP_CALLBACK_OUTPUT a_output)
	{
		if (!a_input || !a_output)
			return TRUE;
		if (a_input->CallbackType == ReadMemoryFailureCallback)
			a_output->Status = S_OK;
		return TRUE;
	}

	/** @brief Writes the minidump and its result in a_shared. It takes its name once it is whole, so a failed one replaces nothing. */
	void WriteMinidump(HANDLE a_process, const wchar_t* a_path, Shared* a_shared, bool a_exception)
	{
		a_shared->written = 0;
		a_shared->error = 0;
		a_shared->bytes = 0;
		const std::wstring part = std::wstring(a_path) + L".tmp";
		const HANDLE file = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) {
			a_shared->error = GetLastError();
			return;
		}
		MINIDUMP_EXCEPTION_INFORMATION info{};
		if (a_exception) {
			info.ThreadId = a_shared->threadId;
			info.ExceptionPointers = reinterpret_cast<PEXCEPTION_POINTERS>(static_cast<std::uintptr_t>(a_shared->exceptionPointers));
			info.ClientPointers = TRUE;  // the pointers are the game's
		}
		MINIDUMP_CALLBACK_INFORMATION callback{ &DumpCallback, nullptr };
		const BOOL written = MiniDumpWriteDump(a_process, GetProcessId(a_process), file,
			static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory), a_exception ? &info : nullptr, nullptr,
			&callback);
		DWORD error = written ? 0 : GetLastError();
		LARGE_INTEGER size{};
		GetFileSizeEx(file, &size);
		CloseHandle(file);
		if (written && !MoveFileExW(part.c_str(), a_path, MOVEFILE_REPLACE_EXISTING))
			error = GetLastError();
		if (error || !written) {
			DeleteFileW(part.c_str());
			a_shared->error = error;
			return;
		}
		a_shared->written = 1;
		a_shared->bytes = static_cast<std::uint64_t>(size.QuadPart);
	}

	std::string Utf8(const wchar_t* a_text)
	{
		if (!a_text || !*a_text)
			return {};
		const int size = WideCharToMultiByte(CP_UTF8, 0, a_text, -1, nullptr, 0, nullptr, nullptr);
		std::string out(size > 0 ? size - 1 : 0, '\0');
		if (size > 1)
			WideCharToMultiByte(CP_UTF8, 0, a_text, -1, out.data(), size, nullptr, nullptr);
		return out;
	}

	/** @brief The directories of every module in the game, for the PDBs that sit beside their DLLs. */
	std::wstring SymbolPath(DWORD a_processId)
	{
		std::wstring path;
		const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, a_processId);
		if (snapshot == INVALID_HANDLE_VALUE)
			return path;
		MODULEENTRY32W entry{ sizeof(entry) };
		for (BOOL ok = Module32FirstW(snapshot, &entry); ok; ok = Module32NextW(snapshot, &entry)) {
			std::wstring dir = entry.szExePath;
			if (const auto slash = dir.find_last_of(L"\\/"); slash != std::wstring::npos)
				dir.resize(slash);
			if (path.find(dir + L";") == std::wstring::npos)
				path += dir + L";";
		}
		CloseHandle(snapshot);
		return path;
	}

	void WriteFrame(FILE* a_out, HANDLE a_process, int a_index, DWORD64 a_address)
	{
		char moduleName[64] = "?";
		IMAGEHLP_MODULE64 module{ sizeof(module) };
		DWORD64 moduleBase = 0;
		if (SymGetModuleInfo64(a_process, a_address, &module)) {
			strncpy_s(moduleName, module.ModuleName, _TRUNCATE);
			moduleBase = module.BaseOfImage;
		}
		alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 512]{};
		auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
		symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
		symbol->MaxNameLen = 511;
		DWORD64 displacement = 0;
		if (SymFromAddr(a_process, a_address, &displacement, symbol)) {
			IMAGEHLP_LINE64 line{ sizeof(line) };
			DWORD lineDisplacement = 0;
			if (SymGetLineFromAddr64(a_process, a_address, &lineDisplacement, &line))
				std::fprintf(a_out, "  %2d  %s!%s+0x%llx  (%s:%lu)\n", a_index, moduleName, symbol->Name, displacement, line.FileName, line.LineNumber);
			else
				std::fprintf(a_out, "  %2d  %s!%s+0x%llx\n", a_index, moduleName, symbol->Name, displacement);
		} else
			std::fprintf(a_out, "  %2d  %s+0x%llx  (0x%016llx)\n", a_index, moduleName, a_address - moduleBase, a_address);
	}

	void WriteThread(FILE* a_out, HANDLE a_process, DWORD a_threadId, bool a_stuck)
	{
		const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, a_threadId);
		if (!thread) {
			std::fprintf(a_out, "\nthread %lu: could not be opened (error %lu)\n", a_threadId, GetLastError());
			return;
		}
		std::string name;
		PWSTR description = nullptr;
		if (SUCCEEDED(GetThreadDescription(thread, &description)) && description) {
			name = Utf8(description);
			LocalFree(description);
		}
		std::fprintf(a_out, "\nthread %lu%s%s%s\n", a_threadId, name.empty() ? "" : " \"", name.c_str(), name.empty() ? "" : "\"");
		if (a_stuck)
			std::fprintf(a_out, "  (the thread the watchdog found stuck)\n");
		if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
			std::fprintf(a_out, "  could not be suspended (error %lu)\n", GetLastError());
			CloseHandle(thread);
			return;
		}
		CONTEXT context{};
		context.ContextFlags = CONTEXT_FULL;
		if (GetThreadContext(thread, &context)) {
			STACKFRAME64 frame{};
			frame.AddrPC.Offset = context.Rip;
			frame.AddrPC.Mode = AddrModeFlat;
			frame.AddrFrame.Offset = context.Rbp;
			frame.AddrFrame.Mode = AddrModeFlat;
			frame.AddrStack.Offset = context.Rsp;
			frame.AddrStack.Mode = AddrModeFlat;
			for (int i = 0; i < kMaxFrames; ++i) {
				if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, a_process, thread, &frame, &context, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
					frame.AddrPC.Offset == 0)
					break;
				WriteFrame(a_out, a_process, i, frame.AddrPC.Offset);
			}
		} else
			std::fprintf(a_out, "  no context (error %lu)\n", GetLastError());
		ResumeThread(thread);
		CloseHandle(thread);
	}

	/** @brief Every thread's stack, the stuck one first, as text. */
	void WriteStacks(HANDLE a_process, const Shared* a_shared)
	{
		FILE* out = nullptr;
		if (_wfopen_s(&out, a_shared->textPath, L"w") != 0 || !out)
			return;
		const DWORD processId = GetProcessId(a_process);
		SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
		const auto searchPath = SymbolPath(processId);
		const bool symbols = SymInitializeW(a_process, searchPath.c_str(), TRUE) != FALSE;
		std::fprintf(out, "Community Shaders hang report: a thread stopped.\nEvery thread's stack follows, the stuck thread first%s.\n",
			symbols ? "" : " (no symbols: SymInitialize failed)");
		std::vector<DWORD> threads;
		const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (snapshot != INVALID_HANDLE_VALUE) {
			THREADENTRY32 entry{ sizeof(entry) };
			for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry))
				if (entry.th32OwnerProcessID == processId && entry.th32ThreadID != a_shared->threadId)
					threads.push_back(entry.th32ThreadID);
			CloseHandle(snapshot);
		}
		if (a_shared->threadId)
			WriteThread(out, a_process, a_shared->threadId, true);
		for (const auto thread : threads)
			WriteThread(out, a_process, thread, false);
		std::fclose(out);
		if (symbols)
			SymCleanup(a_process);
	}
}

int wmain(int a_argc, wchar_t** a_argv)
{
	if (a_argc != 6)
		return 1;
	const HANDLE process = HandleArg(a_argv[1]);
	const HANDLE request = HandleArg(a_argv[2]);
	const HANDLE done = HandleArg(a_argv[3]);
	const HANDLE section = HandleArg(a_argv[4]);
	const wchar_t* crashPath = a_argv[5];
	auto* shared = static_cast<Shared*>(MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Shared)));

	// Until the game exits. A crash request does not end it: a later filter may keep the process alive, and a hang report may follow.
	for (;;) {
		const HANDLE waits[2]{ request, process };
		if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0)
			return 0;
		ResetEvent(request);
		if (!shared) {
			SetEvent(done);
			return 1;
		}
		// A copy: the plugin gives up on a request that takes too long, and writes the next one into the section meanwhile.
		Shared work = *shared;
		if (work.kind == RequestKind::kHang) {
			WriteStacks(process, &work);
			WriteMinidump(process, work.dumpPath, &work, false);
		} else {
			WriteMinidump(process, crashPath, &work, true);
		}
		shared->written = work.written;
		shared->error = work.error;
		shared->bytes = work.bytes;
		shared->answered = work.request;
		SetEvent(done);
	}
}
