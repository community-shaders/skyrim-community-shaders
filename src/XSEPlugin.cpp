#include "Compat/Compat.h"
#include "Compat/ImprovedCamera.h"
#include "Compat/LocalMapEnhanced.h"
#include "Compat/LocalMapUpgrade.h"
#include "Compat/ReShade.h"
#include "CrashDump.h"
#include "Deferred.h"
#include "Diagnostics/Sections/IntelPanel.h"
#include "Diagnostics/Sections/RadeonPanel.h"
#include "Diagnostics/Sections/Recovery.h"
#include "Diagnostics/Sections/Sections.h"
#include "EngineFix.h"
#include "EnginePorts/ForeignHooks/ForeignHooks.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/GraphicsAPI.h"
#include "Features/RenderDoc.h"
#include "Features/Upscaling.h"
#include "GameExit.h"
#include "Globals.h"
#include "HangWatchdog.h"
#include "Hooks.h"
#include "I18n/I18n.h"
#include "Input/PollRecord.h"
#include "Integrity.h"
#include "Menu.h"
#include "Menu/AdvancedSettingsRenderer.h"
#include "Menu/ThemeManager.h"
#include "NativeMenu/NativeMenu.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchorsHost.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Native/DeviceLoss.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderThread.h"
#include "Scheduling/TaskFramework.h"
#include "ShaderCache.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/Physics.h"
#include "Simulation/Publication.h"
#include "Simulation/Step.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/EditorIDCache.h"
#include "Utils/Format.h"
#include "Utils/LogTee.h"
#include "Utils/MenuState.h"
#include "Utils/Runtime.h"
#include "Utils/Switches.h"
#include "Utils/UProfWindow.h"
#include "WindSky.h"

std::list<std::string> errors;

bool Load();

/**
 * @brief Tells Windows that the game's sizes are in pixels, or it enlarges and blurs the window by the display's scaling. Not the
 * second per monitor mode: its title bars grow with the display, which the engine's window sizes don't count with. Before the first window.
 */
static void UsePixelSizes()
{
	// Refused when another plugin or a compatibility setting chose before. That choice stays.
	if (::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE))
		return;
	if (::IsProcessDPIAware())
		logger::info("[Display] the game's awareness of the display's scaling was set before Community Shaders loaded");
	else
		logger::warn("[Display] Windows scales the game's window: something made the game unaware of the display's scaling before Community Shaders loaded");
}

void InitializeLog([[maybe_unused]] spdlog::level::level_enum a_level = spdlog::level::info)
{
#ifndef NDEBUG
	auto sink = std::make_shared<spdlog::sinks::msvc_sink_mt>();
#else
	auto path = logger::log_directory();
	if (!path) {
		util::report_and_fail("Failed to find standard logging directory"sv);
	}

	*path /= std::format("{}.log"sv, Plugin::NAME);
	auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
#endif

#ifndef NDEBUG
	const auto level = spdlog::level::trace;
#else
	const auto level = a_level;
#endif

	auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
	log->set_level(level);
	log->flush_on(spdlog::level::info);

	spdlog::set_default_logger(std::move(log));
	spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] [%t] [%s:%#] %v");
}

SKSE_PLUGIN_LOAD(const SKSE::LoadInterface* a_skse)
{
#ifndef NDEBUG
	while (!REX::W32::IsDebuggerPresent()) {};
#endif
	Diagnostics::Sections::Recovery::AtLoad();
	InitializeLog();
	// SKSE loads plugins on the game's main thread.
	FrameAnchors::LatchMainThread();
	CrashDump::Start();
	logger::info("Loaded {} {} (build {})", Plugin::NAME, Plugin::VERSION.string(), Plugin::BUILD_DESCRIBE);
	UsePixelSizes();
	// Before the first message a player can get.
	I18n::GetSingleton()->InitEarly();
	// The renderer does not support VR's engine loop. Before anything of CS's is installed.
	if (REL::Module::IsVR())
		RenderGraph::Fatal("Skyrim VR", "Community Shaders has no renderer for this game",
			{ .what = T("ui.fatal.vr", "This version of Community Shaders does not support Skyrim VR."),
				.advice = T("ui.fatal.vr_advice", "Turn Community Shaders off in your mod manager, or install an older version that supports Skyrim VR.") });
	// The hooks go to places inside functions, which another build of the game may have moved.
	if (Util::Runtime::Running() == Util::Runtime::Game::Unsupported) {
		const auto game = Util::GetFormattedVersion(REL::Module::get().version());
		const std::string supported(Util::Runtime::kSupported);
		RenderGraph::Fatal("game version", fmt::format("this game is {}, and the supported ones are {}", game, supported),
			{ .what = I18n::GetSingleton()->Format("ui.fatal.game_version", { { "game", game }, { "supported", supported } },
				  "This version of Community Shaders does not support Skyrim {game}. It supports Skyrim {supported}."),
				.advice = T("ui.fatal.game_version_advice", "Change the game to one of these versions, or turn Community Shaders off in your mod manager.") });
	}
	// Before anything reads a switch. The first to set one wins.
	Switches::ApplyEnvironmentFile();
	Switches::ApplyIniFile();
#ifdef CS_RELEASE_PROFILE
	// Release builds turn crash diagnostics on, so a lost device names the GPU work that was running. For CS alone: a DXVK that is the
	// system's d3d11.dll (Proton) would read it from the environment, and its hang mode crashes on AMD cards when a plugin makes a device.
	if (!Switches::IsSet("DXVK_DEBUG"))
		Switches::SetForCS("DXVK_DEBUG", "hang");
#endif
	GraphicsAPI::ApplyAtBoot();
	// A switch that turns off what the renderer needs stops the game here.
	RenderGraph::Engine::Native::ApplySwitches();
	// The AMD GPU capture's tool listens before the device exists, and its profile mode sets the debug label switches.
	Diagnostics::Sections::Radeon::Launch();
	// The Intel GPU capture's counters and pipeline statistics are enabled when the device is created.
	Diagnostics::Sections::Intel::Launch();
	SKSE::Init(a_skse);
	// SKSE::Init replaced the log with CommonLib's; its sinks go behind the fan-out sink, so a diagnostic capture can copy the lines
	// it logs (Utils/LogTee.h).
	Util::LogTee::Install();
	Compat::ReShade::CheckAtLoad();
	RenderGraph::Engine::Native::DeviceLoss::Install();
	GraphicsAPI::LogBoot();
	logger::info("Community Shaders {} | branch: {} | describe: {} | hash: {}{}",
		Util::GetFormattedVersion(Plugin::VERSION),
		Plugin::BUILD_BRANCH.empty() ? "(detached)" : Plugin::BUILD_BRANCH,
		Plugin::BUILD_DESCRIBE,
		Plugin::BUILD_HASH.empty() ? "unknown" : Plugin::BUILD_HASH,
		Plugin::BUILD_DIRTY ? " (dirty)" : "");
	// Every write_call/write_branch stub (14 bytes) comes from this block, which holds about 290. DCLF's switch events take about 400
	// bytes of it for their patched stores' stubs.
	SKSE::AllocTrampoline(1 << 12);
	return Load();
}

SKSE_PLUGIN_VERSION = []() noexcept {
	SKSE::PluginVersionData v;
	v.PluginName(Plugin::NAME.data());
	v.PluginVersion(Plugin::VERSION);
	v.UsesAddressLibrary();
	v.UsesNoStructs();
	return v;
}();

SKSE_PLUGIN_QUERY(const SKSE::QueryInterface*, SKSE::PluginInfo* pluginInfo)
{
	pluginInfo->name = SKSEPlugin_Version.pluginName;
	pluginInfo->infoVersion = SKSE::PluginInfo::kVersion;
	pluginInfo->version = SKSEPlugin_Version.pluginVersion;
	return true;
}

void MessageHandler(SKSE::MessagingInterface::Message* message)
{
	switch (message->type) {
	case SKSE::MessagingInterface::kPreLoadGame:
	case SKSE::MessagingInterface::kNewGame:
		{
			AdvancedSettingsRenderer::ResetDevelopmentConditionsState();
			if (errors.empty())
				Feature::ForEachLoadedFeature("GameReset", [](Feature* feature) { feature->GameReset(); });
			break;
		}
	case SKSE::MessagingInterface::kPostLoad:
		{
			// First, before anything can use the scheduler: every plugin is loaded, so SSETaskSchedulingFramework's copies elect the one that runs
			// it and takes over Skyrim's job lists, before Main's init makes the JobThreads.
			if (errors.empty())
				Scheduling::TaskFramework::Connect();
			else
				Scheduling::TaskFramework::ElectOnly();
			// Every SKSE plugin is loaded: the other mods CS works around.
			Compat::Detect();
			Compat::LocalMapUpgrade::Listen();
			Compat::LocalMapEnhanced::ReadSettings();
			// SceneWriterFramework's copies elect the one that patches the engine's scene writers.
			if (errors.empty())
				globals::features::drawcallLimitFix.PostLoad();
			break;
		}
	case SKSE::MessagingInterface::kPostPostLoad:
		{
			if (errors.empty()) {
				// Nothing unless CS_UPROF_WINDOW names a zone.
				UProfWindow::Install();
				Deferred::Hooks::Install();
				Hooks::Install();
				Util::EditorIDCache::Install();
				EngineFix::InstallOnPostPostLoadFixes();

				globals::state->flatWorldMapLoaded = Compat::IsLoaded(Compat::Mod::FlatMapMarkers);
				if (globals::state->flatWorldMapLoaded)
					logger::info("FlatMapMarkersSSE detected, treating the world map as flat art");

				// A service, not a feature: its capture runs whatever features are loaded.
				Snapshot::RegisterCapture(&Wind::Capture);

				// Whatever features load: a capture of a session one could not start is the most useful.
				Diagnostics::Sections::Install();
				DrawcallLimitFix::InstallCaptureSections();

				// Run feature PostPostLoad() first so features can disable themselves if needed
				Feature::ForEachLoadedFeature("PostPostLoad", [](Feature* feature) { feature->PostPostLoad(); });
				RenderGraph::Engine::Native::RenderThread::InstallFrameCamera();
				Compat::ImprovedCamera::Install();
				// DCLF draws the world, so a DCLF that did not load is a startup error.
				if (!globals::features::drawcallLimitFix.loaded)
					RenderGraph::Engine::Native::RequireDclf("its feature did not load (see its line above)");
				RenderGraph::Engine::ForeignHooks::KeepHooks();
			}

			break;
		}
	case SKSE::MessagingInterface::kDataLoaded:
		{
			CrashDump::KeepFilter();
			for (auto it = errors.begin(); it != errors.end(); ++it) {
				auto& errorMessage = *it;
				RE::DebugMessageBox(std::format("Community Shaders\n{}, will disable all hooks and features", errorMessage).c_str());
			}

			if (errors.empty()) {
				RenderGraph::Engine::Native::ReportEngineFields("game data loaded");
				// Code off the main thread reads which menus are open from these flags, never the UI's menu map.
				Util::MenuState::Watch();
				Input::PollRecord::Install();
				globals::OnDataLoaded();
				RenderGraph::Engine::ForeignHooks::OnDataLoaded();
				HangWatchdog::Start();
				Scheduling::TaskFramework::Get().engineJobs->DataLoaded();
				Simulation::OnDataLoaded();
				Simulation::Lane::OnDataLoaded();
				Simulation::Physics::OnDataLoaded();
				EngineFix::InstallOnDataLoadedFixes();

				auto shaderCache = globals::shaderCache;
				shaderCache->menuLoaded = true;

				while (shaderCache->IsCompiling() && !shaderCache->backgroundCompilation && !globals::game::quitGame) {
					std::this_thread::sleep_for(100ms);
				}

				// Once the shader compile has put the stages in the store. The main menu does not wait for it; a load holds its world until
				// it ends (DCLF's load hold).
				if (!globals::game::quitGame)
					globals::features::drawcallLimitFix.StartPipelinePrecompile();

				if (globals::game::quitGame) {
					logger::info("Game was closed, skipping feature DataLoaded methods");
					break;
				}

				Feature::ForEachLoadedFeature("DataLoaded", [](Feature* feature) { feature->DataLoaded(); });
				// Every hook is in by now. One that finds no room ends the game.
				if (const auto left = SKSE::GetTrampoline().free_size(); left < 512)
					logger::warn("[Hooks] only {} bytes are left in the trampoline: raise the size in AllocTrampoline", left);
				else
					logger::info("[Hooks] {} bytes are left in the trampoline", left);

				NativeMenu::Register();
			}

			break;
		}
	case SKSE::MessagingInterface::kPostLoadGame:
		{
			AdvancedSettingsRenderer::ResetDevelopmentConditionsState();
			if (errors.empty())
				Feature::ForEachLoadedFeature("GameLoaded", [](Feature* feature) { feature->GameLoaded(); });
			break;
		}
	}
}

bool Load()
{
	auto privateProfileRedirectorVersion = Util::GetDllVersion(L"Data/SKSE/Plugins/PrivateProfileRedirector.dll");
	if (privateProfileRedirectorVersion.has_value() && privateProfileRedirectorVersion.value().compare(REL::Version(0, 6, 2)) == std::strong_ordering::less) {
		stl::report_and_fail("Old version of PrivateProfileRedirector detected, 0.6.2+ required if using it."sv);
	}

	auto messaging = SKSE::GetMessagingInterface();
	messaging->RegisterListener("SKSE", MessageHandler);

	globals::OnInit();
	globals::ReInit();

	auto state = globals::state;

	// InitEarly's own lines went to the log that SKSE::Init replaced.
	logger::info("[I18n] Language: {}", I18n::GetSingleton()->GetCurrentLocale());

	state->Load();
	state->LoadTheme();  // Load the active theme preset

	// Initialize theme system - create default themes and discover existing ones
	globals::menu->CreateDefaultThemes();  // Creates JSON files if they don't exist
	auto themeManager = ThemeManager::GetSingleton();
	themeManager->DiscoverThemes();  // Discover all available themes

	auto log = spdlog::default_logger();
	log->set_level(state->GetLogLevel());

	Integrity::Start();

	const std::array incompatibleDLLs = {
		L"Data/SKSE/Plugins/ShaderTools.dll",
		L"Data/SKSE/Plugins/SSEShaderTools.dll",
		L"Data/SKSE/Plugins/SkyrimUpscaler.dll",
		L"Data/SKSE/Plugins/EVLaS.dll",
		L"Data/SKSE/Plugins/AELAS.dll",
		L"Data/SKSE/Plugins/SSEReShadeHelper.dll",
		L"Data/SKSE/Plugins/TAASharpen.dll",
		L"Data/SKSE/Plugins/NVIDIA_Reflex.dll",
		L"Data/SKSE/Plugins/MARA.dll",
		L"Data/SKSE/Plugins/NativeWaterLightStabilizer.dll",
		L"Data/SKSE/Plugins/HorizonFix.dll",
		L"Data/SKSE/Plugins/DynamicWetness.dll",
		L"Data/SKSE/Plugins/NMN_DeformableTerrain.dll",
		L"Data/SKSE/Plugins/NativeMeshLightFlickerFix.dll",
		L"Data/SKSE/Plugins/DripSim.dll",
		L"Data/SKSE/Plugins/DripSimRain.dll",
		L"Data/SKSE/Plugins/FasterTextures.dll",
		L"Data/SKSE/Plugins/TextureDownscaler.dll",
		L"Data/SKSE/Plugins/FasterLighting.dll"
	};

	for (const auto dll : incompatibleDLLs) {
		if (std::filesystem::exists(dll)) {
			auto errorMessage = std::format("Incompatible DLL {} detected", stl::utf16_to_utf8(dll).value_or("<unicode conversion error>"s));
			logger::error("{}", errorMessage);
			errors.push_back(errorMessage);
		}
	}

	const auto path = std::filesystem::path("Data/SKSE/Plugins/SexLabUtil.dll");

	DWORD dummy;
	const auto size = GetFileVersionInfoSizeW(path.c_str(), &dummy);

	if (size) {
		std::vector<std::byte> data(size);

		if (GetFileVersionInfoW(path.c_str(), 0, size, data.data())) {
			VS_FIXEDFILEINFO* info = nullptr;
			UINT infoSize = 0;

			if (VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &infoSize) && info) {
				const auto major = HIWORD(info->dwFileVersionMS);

				if (major < 2) {
					auto errorMessage = std::format("Incompatible version of SexLabUtil.dll detected. Use SexLab P+ instead");
					logger::error("{}", errorMessage);
					errors.push_back(errorMessage);
				}
			}
		}
	}

	auto pushMissingDllError = [&](std::string_view dllName) {
		auto errorMessage = std::format("Required DLL {} was missing", dllName);
		logger::error("{}", errorMessage);
		errors.push_back(errorMessage);
	};

	Scheduling::TaskFramework::Prepare();

	if (!LoadLibrary(L"Data/SKSE/Plugins/EngineFixes.dll")) {
		pushMissingDllError(stl::utf16_to_utf8(L"Data/SKSE/Plugins/EngineFixes.dll").value_or("<unicode conversion error>"s));
	}

	if (errors.empty()) {
		// RenderDoc patches the D3D imports, so load it before capturing the IAT originals.
		globals::features::renderDoc.Load();
		Hooks::InstallEarlyHooks();
		// With the simulation lane or without it, as the setting says.
		Simulation::Install();
		Simulation::Publication::Install();
		GameExit::Install();
		DrawcallLimitFix::InstallPublishers();
		logger::info("Calling feature Load methods");
		Feature::ForEachLoadedFeature("Load", [](Feature* feature) { feature->Load(); });
	} else {
		// Nothing of CS runs in this session, so nothing would mark its end as a good one, and the next start would report a crash.
		Diagnostics::Sections::Recovery::EndedWell();
	}

	return true;
}
