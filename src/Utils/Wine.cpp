#include "Utils/Wine.h"

#include "Utils/Switches.h"

namespace Util::Wine
{
	namespace
	{
		using GetVersion = const char*(__cdecl*)();
		using GetHostVersion = void(__cdecl*)(const char** a_sysname, const char** a_release);

		HMODULE Ntdll() { return ::GetModuleHandleW(L"ntdll.dll"); }

		/** @brief A variable of the environment Wine passed on from the host, or empty. */
		std::string Variable(const char* a_name)
		{
			char value[1024]{};
			const DWORD length = ::GetEnvironmentVariableA(a_name, value, sizeof(value));
			return length > 0 && length < sizeof(value) ? std::string(value, length) : std::string();
		}

		/** @brief Wine passes the host's XDG_* variables on as WINE_HOST_XDG_*, and others under their own name. */
		std::string HostVariable(const char* a_name)
		{
			if (auto value = Variable((std::string("WINE_HOST_") + a_name).c_str()); !value.empty())
				return value;
			return Variable(a_name);
		}

		/**
		 * @brief The host's Wayland socket: WAYLAND_DISPLAY in the host's XDG_RUNTIME_DIR. Wine does not pass WAYLAND_DISPLAY on, so
		 * the compositor's default name, wayland-0, stands in. A snap replaces XDG_RUNTIME_DIR with its own directory below the
		 * host's (/run/user/<uid>/snap.<name>), where no socket is linked: the host's is the directory above.
		 */
		std::string WaylandSocket(bool a_snap)
		{
			std::string display = Variable("WAYLAND_DISPLAY");
			if (display.empty())
				display = "wayland-0";
			if (display.front() == '/')
				return display;
			std::string runtime = HostVariable("XDG_RUNTIME_DIR");
			if (runtime.empty())
				return {};
			if (a_snap) {
				if (const auto slash = runtime.find_last_of('/'); slash != std::string::npos && runtime.compare(slash + 1, 5, "snap.") == 0)
					runtime.resize(slash);
			}
			return runtime + "/" + display;
		}
	}

	bool Running()
	{
		static const bool running = [] {
			const HMODULE ntdll = Ntdll();
			return ntdll && ::GetProcAddress(ntdll, "wine_get_version") != nullptr;
		}();
		return running;
	}

	bool OnLinux()
	{
		static const bool linuxHost = Switches::EqualsNoCase("CS_ORG_D3D12_SIMULATE", "linux") || (Running() && Detect().host != "Darwin");
		return linuxHost;
	}

	Environment Detect()
	{
		Environment environment;
		const HMODULE ntdll = Ntdll();
		if (!Running() || !ntdll)
			return environment;
		environment.wine = true;
		if (const auto getVersion = reinterpret_cast<GetVersion>(::GetProcAddress(ntdll, "wine_get_version")))
			if (const char* version = getVersion())
				environment.version = version;
		if (const auto getHost = reinterpret_cast<GetHostVersion>(::GetProcAddress(ntdll, "wine_get_host_version"))) {
			const char* sysname = nullptr;
			const char* release = nullptr;
			getHost(&sysname, &release);
			if (sysname)
				environment.host = sysname;
		}
		// The desktop process picks the first graphics driver that starts, and every process of that desktop loads the same one.
		const bool x11 = ::GetModuleHandleW(L"winex11.drv") != nullptr;
		const bool wayland = ::GetModuleHandleW(L"winewayland.drv") != nullptr;
		environment.display = x11 == wayland ? Display::kUnknown : x11 ? Display::kX11 :
		                                                                 Display::kWayland;
		environment.waylandRequested = Variable("WINE_GRAPHICS_DRIVER").starts_with("wayland");
		environment.waylandSession = !Variable("WAYLAND_DISPLAY").empty() || HostVariable("XDG_SESSION_TYPE") == "wayland";
		environment.gamescope = !Variable("GAMESCOPE_WAYLAND_DISPLAY").empty();
		environment.snap = !Variable("SNAP_NAME").empty();
		if (environment.waylandSession)
			environment.waylandSocket = WaylandSocket(environment.snap);
		return environment;
	}
}
