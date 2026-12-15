#include "RenderGraph/Engine/Native/Native.h"
#include "Snapshot/EngineReads.h"

#include "DxvkLoader.h"
#include "Features/RenderDoc.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Mode.h"
#include "Utils/Switches.h"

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
		/** @brief Switches that select a DXVK path native mode does not have. Each one set is a startup error. */
		struct Conflict
		{
			const char* name;
			const char* value;
			const char* why;
		};
		constexpr std::array kConflicts{
			Conflict{ "CS_NATIVE_D3D11", "1", "it runs the game on the system D3D11 runtime, not on ORG" },
			Conflict{ "CS_ORG", "0", "native mode is the render graph: it cannot be off" },
			Conflict{ "CS_ORG", "features", "native mode is the render graph: it cannot be off" },
		};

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
			auto* renderer = CS_ENGINE_READ(Renderer, Other, RE::BSGraphics::Renderer::GetSingleton());
			if (!renderer)
				Fail("the engine's renderer", "it does not exist at InitD3D");
			auto& data = renderer->GetRuntimeData();
			REL::Relocation<ID3D11Device**> deviceGlobal{ REL::RelocationID(524729, 411348) };
			REL::Relocation<ID3D11DeviceContext**> contextGlobal{ REL::RelocationID(524771, 411391) };
			return { data.forwarder, *deviceGlobal, data.context, *contextGlobal, data.renderWindows[0].swapChain, data.renderWindows[0].renderView,
				data.renderWindows[0].resourceView };
		}

		/** @brief Names each field that does not hold a native handle and what it holds instead. Empty when all do. */
		std::string FieldProblems()
		{
			const auto fields = ReadFields();
			const auto given = Given();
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
		 * @brief Logs the loaded DLLs that are neither Windows' nor SKSE plugins: overlays, injectors and proxy DLLs in the game's
		 * folder, which no plugin list shows.
		 */
		void LogOtherModules()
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
			std::string out;
			for (const auto module : modules) {
				wchar_t buffer[1024]{};
				const std::wstring path(buffer, ::GetModuleFileNameW(module, buffer, static_cast<DWORD>(std::size(buffer))));
				const auto key = lower(path);
				if (path.empty() || key.starts_with(system) || key.contains(L"\\skse\\plugins\\"))
					continue;
				out += fmt::format("{}{}", out.empty() ? "" : "; ", stl::utf16_to_utf8(path).value_or("?"));
			}
			logger::info("[ORG native] loaded modules besides Windows' and SKSE plugins: {}", out);
		}
	}

	bool Requested()
	{
		return Mode::Native();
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
		RenderGraph::Fatal("native mode (CS_ORG_NATIVE=1)", fmt::format("{}: {}", a_dependency, a_why),
			{ .what = T("ui.fatal.native_start", "The native graphics mode could not start on this setup."), .advice = RenderGraph::GeneralFatalAdvice() });
	}

	void RequireDclf(std::string_view a_cause)
	{
		if (!GraphMode())
			return;
		RenderGraph::Fatal(Requested() ? "native mode (CS_ORG_NATIVE=1)" : "guest mode (DXVK with the render graph)",
			fmt::format("it cannot run without Drawcall Limit Fix: {}. This mode withholds the engine's draws and DCLF draws the world, so the "
						"world would be empty. Turn DCLF on, or run without the render graph (CS_ORG=0).",
				a_cause),
			{ .what = T("ui.fatal.needs_dclf", "This graphics mode needs the Drawcall Limit Fix feature, which is turned off or could not start."),
				.advice = T("ui.fatal.needs_dclf_advice", "Turn Drawcall Limit Fix on.") + ("\n\n" + RenderGraph::GeneralFatalAdvice()) });
	}

	void ApplySwitches()
	{
		// DCLF draws the world's geometry in native and guest mode, and the engine's draws are dropped there.
		if (std::ranges::contains(Switches::List("CS_DISABLE_FEATURES"), std::string_view("DrawcallLimitFix")))
			RequireDclf("CS_DISABLE_FEATURES names DrawcallLimitFix");
		if (::Switches::Value("CS_DCLF") == "0")
			RequireDclf("CS_DCLF=0");
		if (!Requested())
			return;
		for (const auto& conflict : kConflicts) {
			if (Switches::Equals(conflict.name, conflict.value))
				Fail(fmt::format("{}={}", conflict.name, conflict.value), conflict.why);
		}
		Stage("switches", "no conflicting switch is set");
		// D3D12 sets no DCLF switch. DCLF reads the device's indirect-command features at setup: without pipeline sets it draws
		// colour with plain draws only (DrawPipelines::DeviceGenerated).
	}

	void CheckStartup()
	{
		if (!Requested())
			return;
		if (DxvkLoader::IsLoaded())
			Fail("DXVK", "dxvk_d3d11.dll was loaded");
		if (::GetModuleHandleW(L"dxvk_d3d11.dll") || ::GetModuleHandleW(L"dxvk_dxgi.dll"))
			Fail("another plugin", "a DXVK DLL is in the process (another mod loads DXVK)");
		// RenderDoc captures the native device (its Vulkan or D3D12 layer), not the engine's D3D11.
		if (RenderDoc::IsLoaded())
			logger::info("[ORG native] RenderDoc is loaded: its captures hold the native device's frames");
		// Streamline stands down until it runs on the native device, so upscaling falls back to TAA.
		Stage("checks", "DXVK is not loaded, and no feature that needs it is on");
	}

	std::filesystem::path RuntimeDirectory()
	{
		return DxvkLoader::GetRuntimeDir();
	}

	void NoteDeviceCreationCaller(const void* a_caller)
	{
		if (Requested())
			logger::info("[ORG native] device creation: CS's hook was called by {}", Tripwire::DescribeCode(a_caller));
	}

	void BeforeInitD3D(const void* a_caller, const void* a_target)
	{
		if (!Requested())
			return;
		logger::info("[ORG native] InitD3D: CS's hook was called by {} and calls {}", Tripwire::DescribeCode(a_caller), Tripwire::DescribeCode(a_target));
		LogOtherModules();
		const auto problems = FieldProblems();
		g_replacedBefore = !problems.empty();
		if (g_replacedBefore)
			logger::warn("[ORG native] before InitD3D, {}", problems);
	}

	void AfterInitD3D()
	{
		if (!Requested())
			return;
		const auto fields = ReadFields();
		if (const auto problems = FieldProblems(); !problems.empty()) {
			std::string owner;
			for (const void* object : { fields.swapChain, fields.device, fields.deviceGlobal, fields.context, fields.contextGlobal }) {
				if (owner.empty())
					owner = Tripwire::ReplacingModule(object);
			}
			::RenderGraph::Fatal("native mode (CS_ORG_NATIVE=1)",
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
		if (!Active())
			return;
		if (const auto problems = FieldProblems(); !problems.empty())
			logger::warn("[ORG native] {}: {}", a_when, problems);
		else
			logger::info("[ORG native] {}: the engine still holds the native handles; swap chain {}", a_when,
				Tripwire::DescribeObject(ReadFields().swapChain, Tripwire::Kind::SwapChain));
	}
}

namespace RenderGraph::Engine
{
	bool GraphMode()
	{
		return Mode::Graph();
	}

	bool DrivesFrame()
	{
		return GraphMode();
	}
}
