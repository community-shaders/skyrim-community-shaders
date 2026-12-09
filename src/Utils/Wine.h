#pragma once

#include <string>

/**
 * @brief What CS can learn about the Wine (Proton, CrossOver) it runs under: the host system and the display server Wine draws
 * through. HDR Display uses it to say which part of the host keeps HDR away.
 */
namespace Util::Wine
{
	/** @brief The display server Wine's graphics driver talks to. */
	enum class Display
	{
		kUnknown,  // neither driver's module is loaded yet (no window), or both are
		kX11,      // winex11.drv: an X server, XWayland on a Wayland desktop. X11 has no HDR.
		kWayland,  // winewayland.drv: a Wayland compositor
	};

	/**
	 * @brief The Wine environment, read from ntdll's Wine exports, the loaded graphics driver and the Unix environment Wine passes on
	 * (the host's XDG_* variables as WINE_HOST_XDG_*; WAYLAND_DISPLAY is not passed on).
	 */
	struct Environment
	{
		bool wine = false;        // ntdll exports wine_get_version
		std::string version;      // Wine's version
		std::string host;         // the host system's name (wine_get_host_version): "Linux", "Darwin"
		Display display = Display::kUnknown;
		bool waylandRequested = false;  // WINE_GRAPHICS_DRIVER names Wayland first (Proton's PROTON_ENABLE_WAYLAND sets it)
		bool waylandSession = false;    // the desktop is a Wayland session: WAYLAND_DISPLAY, or the host's XDG_SESSION_TYPE
		bool gamescope = false;         // GAMESCOPE_WAYLAND_DISPLAY is set: the game runs inside gamescope
		bool snap = false;              // SNAP_NAME is set: Steam runs as a snap, whose sandbox has its own XDG_RUNTIME_DIR
		std::string waylandSocket;      // the host's Wayland socket path, outside a snap's sandbox; empty when unknown
	};

	/** @brief Reads the environment. Any thread. The display is known only once the process has a window. */
	Environment Detect();

	/** @brief Whether the process runs under Wine. Any thread; cached. */
	bool Running();
}
