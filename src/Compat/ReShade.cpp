#include "Compat/ReShade.h"

#include "I18n/I18n.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Mode.h"
#include "Utils/FileSystem.h"
#include "Utils/Modules.h"
#include "Utils/WinApi.h"
#include "Utils/Wine.h"

#include <Psapi.h>
#include <dxgi1_2.h>

namespace Compat::ReShade
{
	namespace
	{
		// Both are written once, at plugin load.
		std::string g_idleFile;
		bool g_wrapsD3D12 = false;

		/** @brief Whether a ReShade at this path was loaded in place of a DirectX DLL, and not as the Vulkan layer. */
		bool StandsInForDirectX(const std::filesystem::path& a_path)
		{
			auto name = a_path.stem().wstring();
			::CharLowerBuffW(name.data(), static_cast<DWORD>(name.size()));
			// ReShade knows its role by these names too. A loader such as OptiScaler takes it from the game folder under its own name.
			return name == L"dxgi" || name.starts_with(L"d3d") || _wcsicmp(a_path.parent_path().c_str(), std::filesystem::path(Util::ModulePath(::GetModuleHandleW(nullptr))).parent_path().c_str()) == 0;
		}

		/** @brief The loaded ReShade that stands in for a DirectX DLL, or null. ReShade marks itself with the export. */
		HMODULE Find()
		{
			std::vector<HMODULE> modules(2048);
			DWORD bytes = 0;
			if (!::K32EnumProcessModules(::GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &bytes))
				return nullptr;
			modules.resize((std::min)(modules.size(), bytes / sizeof(HMODULE)));
			const auto found = std::ranges::find_if(modules, [](HMODULE a_module) { return ::GetProcAddress(a_module, "ReShadeVersion") && StandsInForDirectX(Util::ModulePath(a_module)); });
			return found != modules.end() ? *found : nullptr;
		}

		/**
		 * @brief Loads Windows' dxgi.dll by its path and tells whether ReShade wraps the factories it makes, as the driver will make its own.
		 * Without that the driver's first presents crash.
		 */
		bool WatchesSystemDxgi(HMODULE a_reshade)
		{
			wchar_t system[MAX_PATH]{};
			::GetSystemDirectoryW(system, MAX_PATH);
			const HMODULE dxgi = ::LoadLibraryW((std::filesystem::path(system) / L"dxgi.dll").c_str());
			const auto create = dxgi ? reinterpret_cast<decltype(&::CreateDXGIFactory1)>(::GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
			winrt::com_ptr<IDXGIFactory2> factory;
			if (!create || FAILED(create(IID_PPV_ARGS(factory.put()))))
				return false;
			// ReShade returns an object of its own, or replaces this entry in DXGI's.
			constexpr std::size_t kCreateSwapChainForHwnd = 15;
			const auto* const entry = (*reinterpret_cast<const void* const* const*>(factory.get()))[kCreateSwapChainForHwnd];
			return Util::ModuleAt(entry) == a_reshade;
		}
	}

	void CheckAtLoad()
	{
		const HMODULE reshade = Find();
		if (!reshade)
			return;
		const std::filesystem::path path(Util::ModulePath(reshade));
		const auto file = Util::PathHelpers::ToUtf8(path.filename());
		const auto version = Util::GetDllVersion(path.wstring()).value_or(REL::Version{});
		if (RenderGraph::Mode::NativeD3D12()) {
			g_wrapsD3D12 = true;
			logger::info("[ReShade] {} is ReShade {}, which works with DirectX 12", file, version.string("."));
			return;
		}

		// The first version that reads RESHADE_DISABLE_EFFECT_RUNTIME. It asks at every swap chain.
		const bool canIdle = version >= REL::Version(6, 9, 0);
		const bool watches = WatchesSystemDxgi(reshade);
		if (!canIdle || !watches || !::SetEnvironmentVariableW(L"RESHADE_DISABLE_EFFECT_RUNTIME", L"1")) {
			RenderGraph::Fatal("ReShade",
				fmt::format("{} is ReShade {} for DirectX, and the graphics mode is Vulkan; it {} be told to stay idle, and it {} Windows' dxgi.dll", file,
					version.string("."), canIdle ? "can" : "can't", watches ? "watches" : "doesn't watch"),
				{ .what = I18n::GetSingleton()->Format("ui.fatal.reshade_directx", { { "file", file } },
					  "ReShade is installed for DirectX, as {file} in the game folder, but Community Shaders draws the game with Vulkan. The two don't work together."),
					// Linux has no DirectX 12 to change to (Features/GraphicsAPI.cpp).
					.advice = Util::Wine::OnLinux() ? I18n::GetSingleton()->Format("ui.fatal.reshade_directx_advice_linux", { { "file", file } },
														  "Remove {file} from the game folder. It is ReShade for DirectX, and on Linux the game runs on Vulkan only.") :
					                                  I18n::GetSingleton()->Format("ui.fatal.reshade_directx_advice",
														  { { "file", file }, { "ini", Util::PathHelpers::ToUtf8(Util::PathHelpers::GetFeatureIniPath("GraphicsAPI")) } },
														  "- To use ReShade with Vulkan: remove {file} from the game folder, then run ReShade's installer again and choose Vulkan.\n"
														  "- To use the ReShade you have: let Community Shaders draw with DirectX 12, with these lines in {ini}:\n\n[Override]\nMode = d3d12\n\n"
														  "- To play without ReShade: remove {file} from the game folder.") });
		}
		g_idleFile = file;
		logger::warn("[ReShade] {} is ReShade {} for DirectX, and the graphics mode is Vulkan: it is told to make no effects. Its Vulkan install, or DirectX 12, would work", file,
			version.string("."));
	}

	bool WrapsD3D12() { return g_wrapsD3D12; }

	const std::string& IdleFile() { return g_idleFile; }
}
