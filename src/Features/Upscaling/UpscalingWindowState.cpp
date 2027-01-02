// Window state for the Upscaling feature: minimized, focus and size/move.

#include "Features/Upscaling.h"

#include <Windows.h>

void Upscaling::NotifyWindowModifying(bool a_modifying)
{
	s_windowModifying.store(a_modifying, std::memory_order_relaxed);
}

namespace
{
	bool IsWindowMinimized()
	{
		static HWND s_window = nullptr;
		if (!s_window && globals::d3d::swapChain) {
			DXGI_SWAP_CHAIN_DESC desc{};
			if (SUCCEEDED(globals::d3d::swapChain->GetDesc(&desc)))
				s_window = desc.OutputWindow;
		}
		return s_window && IsIconic(s_window);
	}

	/** @brief Whether another process has the foreground. While no window has it, the last answer stays. */
	bool ReadUnfocused()
	{
		if (const auto foregroundWindow = GetForegroundWindow()) {
			DWORD foregroundProcess = 0;
			GetWindowThreadProcessId(foregroundWindow, &foregroundProcess);
			if (foregroundProcess != 0)
				Upscaling::s_windowUnfocused.store(foregroundProcess != GetCurrentProcessId(), std::memory_order_relaxed);
		}

		return Upscaling::s_windowUnfocused.load(std::memory_order_relaxed);
	}
}

void Upscaling::LatchWindowState()
{
	const bool suspended = IsWindowMinimized() || s_windowModifying.load(std::memory_order_relaxed);
	const bool unfocused = ReadUnfocused();
	s_upscalerSuspendedLatched.store(suspended, std::memory_order_relaxed);
	s_windowUnusableLatched.store(suspended || unfocused, std::memory_order_relaxed);
}

bool Upscaling::IsUpscalerSuspended()
{
	return s_upscalerSuspendedLatched.load(std::memory_order_relaxed);
}

bool Upscaling::IsWindowUnusable()
{
	return s_windowUnusableLatched.load(std::memory_order_relaxed);
}
