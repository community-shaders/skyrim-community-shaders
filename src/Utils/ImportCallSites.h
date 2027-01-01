#pragma once

#include <Windows.h>
#include <cstddef>

namespace Util
{
	/**
	 * @brief Points every `call`/`jmp qword ptr [rip+X]` of the game's module that reads the IAT slot of a_dll!a_function at a slot in SKSE's
	 * trampoline that holds a_replacement. Returns their number.
	 *
	 * An IAT patch does not last: after each LoadLibrary, RenderDoc overwrites every d3d11.dll and dxgi.dll slot with its own hook, which calls
	 * the system's runtime, and CS's device would never be made. Other references to the slot (`mov reg, [slot]`) stay and are counted in the log.
	 */
	std::size_t RedirectImportCallSites(HMODULE a_module, const char* a_dll, const char* a_function, void* a_replacement);
}
