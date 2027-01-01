#include "RenderGraph/Native/Native.h"
#include "Snapshot/EngineReads.h"

#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/RenderDoc.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "RenderGraph/Fatal.h"
#include "Utils/CodeAddress.h"
#include "Utils/Modules.h"
#include "Utils/Switches.h"
#include "Utils/WinApi.h"

#include <Psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <ranges>
#include <string>
#include <vector>

namespace RenderGraph::Engine::Native
{
	namespace
	{
		std::atomic<int> g_stage{ 0 };
		bool g_replacedBefore = false;  // a field was already wrong before InitD3D; the engine's startup thread only

		/** @brief The engine's copies of its device objects. */
		struct EngineFields
		{
			const void* device = nullptr;
			const void* deviceGlobal = nullptr;
			const void* context = nullptr;
			const void* contextGlobal = nullptr;
			const void* swapChain = nullptr;
			const void* renderView = nullptr;
			const void* resourceView = nullptr;
		};

		EngineFields ReadFields()
		{
			auto* renderer = CS_ENGINE_READ(Renderer, RE::BSGraphics::Renderer::GetSingleton());
			if (!renderer)
				Fail("the engine's renderer", "it does not exist at InitD3D");
			auto& data = renderer->GetRuntimeData();
			REL::Relocation<ID3D11Device**> deviceGlobal{ REL::RelocationID(524729, 411348) };
			REL::Relocation<ID3D11DeviceContext**> contextGlobal{ REL::RelocationID(524771, 411391) };
			return { data.forwarder, *deviceGlobal, data.context, *contextGlobal, data.renderWindows[0].swapChain, data.renderWindows[0].renderView,
				data.renderWindows[0].resourceView };
		}

		/** @brief Names each field without a native handle and what it holds instead. */
		std::string FieldProblems()
		{
			const auto fields = ReadFields();
			const auto given = Tripwire::EngineHandles();
			std::string out;
			const auto check = [&](const char* a_name, const void* a_held, const void* a_given, Tripwire::Kind a_kind) {
				if (a_held == a_given && Tripwire::IsHandle(a_held))
					return;
				out += fmt::format("{}{} is {}", out.empty() ? "" : "; ", a_name, Tripwire::DescribeObject(a_held, a_kind));
				out += a_held == a_given ? ", the object CS gave with its vtable replaced" : fmt::format(", CS gave {}", fmt::ptr(a_given));
			};
			check("the renderer's device", fields.device, given.device, Tripwire::Kind::Device);
			check("the device global", fields.deviceGlobal, given.device, Tripwire::Kind::Device);
			check("the renderer's context", fields.context, given.context, Tripwire::Kind::DeviceContext);
			check("the context global", fields.contextGlobal, given.context, Tripwire::Kind::DeviceContext);
			check("window 0's swap chain", fields.swapChain, given.swapChain, Tripwire::Kind::SwapChain);
			return out;
		}

		/**
		 * @brief Whether a DLL can sit between the driver and the screen: a graphics DLL in the game's folder, or an overlay that hooks the present.
		 * Both arguments are lower case.
		 */
		bool WrapsPresents(std::wstring_view a_path, std::wstring_view a_gameFolder)
		{
			const auto file = a_path.substr(a_path.find_last_of(L'\\') + 1);
			constexpr std::array<std::wstring_view, 4> graphics{ L"dxgi.dll", L"d3d11.dll", L"d3d12.dll", L"d3d9.dll" };
			// Steam's and RivaTuner's (each a hook and a Vulkan layer), Discord's and OBS's.
			constexpr std::array<std::wstring_view, 6> overlays{ L"gameoverlayrenderer64.dll", L"steamoverlayvulkanlayer64.dll", L"rtsshooks64.dll", L"rtssvklayer64.dll",
				L"discordhook64.dll", L"graphics-hook64.dll" };
			return std::ranges::contains(overlays, file) || (a_path.substr(0, a_path.size() - file.size()) == a_gameFolder && std::ranges::contains(graphics, file));
		}

		/** @brief Logs the SKSE plugins' files, then the overlays, injectors and proxy DLLs. Those that can wrap the presents come with version and
		*  product. */
		void LogModules()
		{
			const auto lower = [](std::wstring a_text) {
				::CharLowerBuffW(a_text.data(), static_cast<DWORD>(a_text.size()));
				return a_text;
			};
			wchar_t windows[MAX_PATH]{};
			const UINT length = ::GetSystemWindowsDirectoryW(windows, MAX_PATH);
			const std::wstring system = lower(std::wstring(windows, (std::min)(length, static_cast<UINT>(MAX_PATH)))) + L"\\";
			std::vector<HMODULE> modules(2048);
			DWORD bytes = 0;
			if (!::K32EnumProcessModules(::GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &bytes))
				return;
			modules.resize((std::min)(modules.size(), bytes / sizeof(HMODULE)));
			std::wstring gameFolder = lower(Util::ModulePath(::GetModuleHandleW(nullptr)));
			gameFolder.resize(gameFolder.find_last_of(L'\\') + 1);
			std::string plugins, out;
			for (const auto module : modules) {
				const auto path = Util::ModulePath(module);
				const auto key = lower(path);
				if (path.empty() || key.starts_with(system))
					continue;
				if (key.contains(L"\\skse\\plugins\\")) {
					plugins += fmt::format("{}{}", plugins.empty() ? "" : ", ", Util::ModuleFileName(module));
					continue;
				}
				out += fmt::format("{}{}", out.empty() ? "" : "; ", stl::utf16_to_utf8(path).value_or("?"));
				if (WrapsPresents(key, gameFolder)) {
					const auto version = Util::GetDllVersion(path);
					const auto product = Util::GetDllProductName(path);
					out += fmt::format(" ({}, {})", version ? version->string(".") : "no version", product.empty() ? "no product name" : product);
				}
			}
			logger::info("[ORG native] loaded DLLs in SKSE's plugin folder: {}", plugins);
			logger::info("[ORG native] loaded modules besides Windows' and SKSE plugins: {}", out);
		}
	}

	void Stage(std::string_view a_stage, std::string_view a_detail)
	{
		const int number = g_stage.fetch_add(1, std::memory_order_relaxed) + 1;
		if (a_detail.empty())
			logger::info("[ORG native] stage {}: {}", number, a_stage);
		else
			logger::info("[ORG native] stage {}: {}: {}", number, a_stage, a_detail);
	}

	void Fail(std::string_view a_dependency, std::string_view a_why)
	{
		RenderGraph::Fatal("native rendering", fmt::format("{}: {}", a_dependency, a_why),
			{ .what = T("ui.fatal.native_start", "Community Shaders could not start drawing the game on this setup."), .advice = RenderGraph::GeneralFatalAdvice() });
	}

	void RequireDclf(std::string_view a_cause)
	{
		RenderGraph::Fatal("native rendering",
			fmt::format("it cannot run without Drawcall Limit Fix: {}. CS withholds the engine's draws and DCLF draws the world, so the "
						"world would be empty.",
				a_cause),
			{ .what = T("ui.fatal.needs_dclf", "Drawcall Limit Fix, the part of Community Shaders that draws the world, could not start."),
				.advice = T("ui.fatal.needs_dclf_advice", "If the details name another mod, update or remove it. If you set CS_DCLF=0 or CS_DISABLE_FEATURES, take it out again.") + ("\n\n" + RenderGraph::GeneralFatalAdvice()) });
	}

	void ApplySwitches()
	{
		// DCLF draws the world's geometry.
		if (std::ranges::contains(Switches::List("CS_DISABLE_FEATURES"), std::string_view("DrawcallLimitFix")))
			RequireDclf("CS_DISABLE_FEATURES names DrawcallLimitFix");
		if (::Switches::Value("CS_DCLF") == "0")
			RequireDclf("CS_DCLF=0");
	}

	void CheckStartup()
	{
		if (::GetModuleHandleW(L"dxvk_d3d11.dll") || ::GetModuleHandleW(L"dxvk_dxgi.dll"))
			Fail("another plugin", "a DXVK DLL is in the process (another mod loads DXVK)");
		if (RenderDoc::IsLoaded())
			logger::info("[ORG native] RenderDoc is loaded: its captures hold the native device's frames");
		Stage("checks", "no other mod loaded DXVK");
	}

	void NoteDeviceCreationCaller(const void* a_caller)
	{
		logger::info("[ORG native] device creation: CS's hook was called by {}", Util::CodeAddress::DescribeTarget(a_caller));
	}

	void BeforeInitD3D(const void* a_caller, const void* a_target)
	{
		logger::info("[ORG native] InitD3D: CS's hook was called by {} and calls {}", Util::CodeAddress::DescribeTarget(a_caller), Util::CodeAddress::DescribeTarget(a_target));
		LogModules();
		const auto problems = FieldProblems();
		g_replacedBefore = !problems.empty();
		if (g_replacedBefore)
			logger::warn("[ORG native] before InitD3D, {}", problems);
	}

	void AfterInitD3D()
	{
		const auto fields = ReadFields();
		if (const auto problems = FieldProblems(); !problems.empty()) {
			std::string owner;
			for (const void* object : { fields.swapChain, fields.device, fields.deviceGlobal, fields.context, fields.contextGlobal }) {
				if (owner.empty())
					owner = Tripwire::ReplacingModule(object);
			}
			::RenderGraph::Fatal("native rendering",
				fmt::format("the engine does not hold the objects CS gave it; replaced {} InitD3D: {}", g_replacedBefore ? "before" : "during", problems),
				{ .what = owner.empty() ? std::string(T("ui.fatal.replaced", "Another mod or overlay changed how Skyrim draws to the screen, which the native graphics mode cannot work with.")) :
				                          I18n::GetSingleton()->Format("ui.fatal.replaced_by", { { "file", owner } },
											  "Another mod or overlay changed how Skyrim draws to the screen, which the native graphics mode cannot work with. "
											  "It looks like this file did it: {file}"),
					.advice = T("ui.fatal.replaced_advice",
								  "Turn off that mod or overlay. ReShade, frame rate counters and recording tools are common ones.") +
					          ("\n\n" + ::RenderGraph::GeneralFatalAdvice()) });
		}
		Stage("engine init", fmt::format("InitD3D ran on the handles: device {}, context {}, swap chain {}; window 0's views {} / {}",
								 Tripwire::DescribeObject(fields.device, Tripwire::Kind::Device), Tripwire::DescribeObject(fields.context, Tripwire::Kind::DeviceContext),
								 Tripwire::DescribeObject(fields.swapChain, Tripwire::Kind::SwapChain), fmt::ptr(fields.renderView), fmt::ptr(fields.resourceView)));
	}

	void ReportEngineFields(std::string_view a_when)
	{
		if (const auto problems = FieldProblems(); !problems.empty())
			logger::warn("[ORG native] {}: {}", a_when, problems);
		else
			logger::info("[ORG native] {}: the engine still holds the native handles; swap chain {}", a_when,
				Tripwire::DescribeObject(ReadFields().swapChain, Tripwire::Kind::SwapChain));
	}
}
