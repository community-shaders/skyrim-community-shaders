// Window state for the Upscaling feature: minimized, focus, size/move and display power.
// Each frame latches one answer at its Begin so every reader in the frame agrees.
// It is kept apart from Upscaling.cpp because it only reads the OS window state.

#include "Features/Upscaling.h"

#include "Utils/Switches.h"
#include <Windows.h>

bool Upscaling::IsWindowMinimized()
{
	// Suspend all Streamline work while the swapchain cannot present.
	static HWND s_window = nullptr;
	if (!s_window && globals::d3d::swapChain) {
		DXGI_SWAP_CHAIN_DESC desc{};
		if (SUCCEEDED(globals::d3d::swapChain->GetDesc(&desc)))
			s_window = desc.OutputWindow;
	}
	return s_window && IsIconic(s_window);
}

void Upscaling::NotifyWindowFocus(bool a_focused)
{
	s_windowUnfocused.store(!a_focused, std::memory_order_relaxed);
}

void Upscaling::NotifyWindowModifying(bool a_modifying)
{
	s_windowModifying.store(a_modifying, std::memory_order_relaxed);
}

void Upscaling::NotifyDisplayState(bool a_on)
{
	// Windows reports the current state on registering, which is not a change.
	if (s_displayOff.exchange(!a_on, std::memory_order_relaxed) == !a_on)
		return;
	logger::info("[Upscaling] the display turned {}", a_on ? "on" : "off");
}

namespace
{
	/** @brief The window state now: minimized, or being sized or moved. */
	bool ReadUpscalerSuspended()
	{
		return Upscaling::IsWindowMinimized() || Upscaling::s_windowModifying.load(std::memory_order_relaxed);
	}

	/** @brief The window state now: minimized, unfocused (unless CS_UPSCALE_UNFOCUSED=1), or being sized or moved. */
	bool ReadWindowUnusable()
	{
		// CS_TEST_UNFOCUSED=1: a test run that is the tabbed-out window, whatever has the foreground.
		static const bool s_forceUnfocused = Switches::On("CS_TEST_UNFOCUSED");
		if (s_forceUnfocused)
			Upscaling::s_windowUnfocused.store(true, std::memory_order_relaxed);
		else if (const auto foregroundWindow = GetForegroundWindow()) {
			DWORD foregroundProcess = 0;
			GetWindowThreadProcessId(foregroundWindow, &foregroundProcess);
			if (foregroundProcess != 0)
				Upscaling::s_windowUnfocused.store(foregroundProcess != GetCurrentProcessId(), std::memory_order_relaxed);
		}

		// CS_UPSCALE_UNFOCUSED=1: unattended test runs on another monitor keep frame generation and HDR's composite while another
		// process has the foreground; minimized and size/move still suspend.
		static const bool s_ignoreFocus = Switches::On("CS_UPSCALE_UNFOCUSED");

		return ReadUpscalerSuspended() || (!s_ignoreFocus && Upscaling::s_windowUnfocused.load(std::memory_order_relaxed));
	}
}

void Upscaling::LatchWindowState()
{
	s_windowUnusableLatched.store(ReadWindowUnusable(), std::memory_order_relaxed);
	s_upscalerSuspendedLatched.store(ReadUpscalerSuspended(), std::memory_order_relaxed);
	s_windowLatched.store(true, std::memory_order_release);
}

bool Upscaling::IsUpscalerSuspended()
{
	if (s_windowLatched.load(std::memory_order_acquire))
		return s_upscalerSuspendedLatched.load(std::memory_order_relaxed);
	return ReadUpscalerSuspended();
}

bool Upscaling::IsWindowUnusable()
{
	// Once frames begin, a frame reads one answer from its Begin to the next. Before the first Begin, the window is read now.
	if (s_windowLatched.load(std::memory_order_acquire))
		return s_windowUnusableLatched.load(std::memory_order_relaxed);
	return ReadWindowUnusable();
}
