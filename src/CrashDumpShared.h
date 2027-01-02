#pragma once

// The section shared by the plugin (src/CrashDump.cpp) and the crash dump helper (tools/crash-dump-helper/main.cpp), which builds
// without the plugin's PCH: plain C++ only.

#include <cstdint>

namespace CrashDump
{
	enum class RequestKind : std::uint32_t
	{
		kCrash = 0,  ///< a minidump of the fault that is ending the process, to the path on the helper's command line
		kHang = 1    ///< every thread's stack as text to textPath, then a minidump to dumpPath
	};

	/** @brief The plugin writes a request, the helper the answer (written, error, bytes, answered). */
	struct Shared
	{
		std::uint32_t threadId;  ///< a crash's faulting thread, or a hang's stuck thread
		RequestKind kind;
		std::uint64_t exceptionPointers;  ///< a crash's EXCEPTION_POINTERS* in the game's address space
		wchar_t dumpPath[1024];           ///< a hang's minidump
		wchar_t textPath[1024];           ///< a hang's stacks
		std::uint32_t written;            ///< 1 when the minidump was written
		std::uint32_t error;              ///< else the Win32 error it failed with (MiniDumpWriteDump's or CreateFile's)
		std::uint64_t bytes;              ///< the minidump's size
		std::uint32_t request;            ///< the request's number
		std::uint32_t answered;           ///< the number of the request that written, error and bytes are of
	};
}
