#include "Compat/Compat.h"
#include "Compat/ImprovedCamera.h"
#include "Compat/SimpleDualSheath.h"
#include "Deferred.h"
#include "Diagnostics/Sections/RadeonPanel.h"
#include "Diagnostics/Sections/Recovery.h"
#include "Diagnostics/Sections/Sections.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/GraphicsAPI.h"
#include "Features/RenderDoc.h"
#include "Features/Upscaling.h"
#include "Features/RemoteControl/GpuCountersTrace.h"
#include "Diagnostics/RefWatch.h"
#include "Diagnostics/Sections/IntelPanel.h"
#include "EngineZones.h"
#include "FrameAnnotations.h"
#include "Globals.h"
#include "D3DX9MathUpgrade.h"
#include "Hooks.h"
#include "I18n/I18n.h"
#include "Integrity.h"
#include "Menu.h"
#include "Menu/AdvancedSettingsRenderer.h"
#include "Menu/ThemeManager.h"
#include "NativeMenu/NativeMenu.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderThread.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Testing/OrgCommands.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/EditorIDCache.h"
#include "Utils/LogTee.h"
#include "Utils/MenuState.h"
#include "CrashDump.h"
#include "HangWatchdog.h"
#include "Scheduling/EngineJobs.h"
#include "Testing/CaptureTest.h"
#include "Testing/ChainHookTest.h"
#include "Testing/MenuUnderlay.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/Physics.h"
#include "Simulation/Publication.h"
#include "Simulation/Step.h"
#include "Scheduling/EngineThreads.h"
#include "Testing/LodCoverage.h"
#include "Testing/PageHeapReads.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"
#include "Utils/UProfWindow.h"
#include "Snapshot/Publication.h"
#include "Wind.h"

std::list<std::string> errors;

bool Load();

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
	// SKSE loads plugins on the game's main thread, the one that renders: the render graph's anchors run only there.
	FrameAnchors::LatchMainThread();
	CrashDump::Start();
	logger::info("Loaded {} {} (build {})", Plugin::NAME, Plugin::VERSION.string(), Plugin::BUILD_DESCRIBE);
	// CommunityShaders.env, then the test configuration, before anything reads a switch.
	Switches::ApplyEnvironmentFile();
	Testing::LoadConfig();
	Testing::InstallPageHeapReads();
#ifdef CS_RELEASE_PROFILE
	// Test builds turn crash diagnostics on unless something already set DXVK_DEBUG: device faults, GPU checkpoints and CS's
	// crash markers name the GPU work that was running when a device is lost.
	if (!Switches::IsSet("DXVK_DEBUG"))
		Switches::Set("DXVK_DEBUG", "hang");
#endif
	// The graphics API (DXVK Vulkan, native Vulkan or native D3D12): sets CS_ORG_NATIVE and CS_ORG_NATIVE_BACKEND for it.
	GraphicsAPI::ApplyAtBoot();
	// Every mode question reads what this works out from those switches.
	RenderGraph::Mode::Resolve();
	// The port switches native and guest mode turn on, before anything reads them.
	RenderGraph::Engine::Native::ApplySwitches();
	// The AMD GPU capture's tool listens before the device exists, and its profile mode sets the debug label switches.
	Diagnostics::Sections::Radeon::Launch();
	// The Intel GPU capture's counters and pipeline statistics are enabled when the device is created.
	Diagnostics::Sections::Intel::Launch();
	SKSE::Init(a_skse);
	// SKSE::Init replaced the log with CommonLib's; its sinks go behind the fan-out sink, so a diagnostic capture can copy the lines
	// it logs (Utils/LogTee.h).
	Util::LogTee::Install();
	Testing::InstallLogWatcher();
	Testing::InstallLodCoverage();
	GraphicsAPI::LogBoot();
	logger::info("Community Shaders {} | branch: {} | describe: {} | hash: {}{}",
		Util::GetFormattedVersion(Plugin::VERSION),
		Plugin::BUILD_BRANCH.empty() ? "(detached)" : Plugin::BUILD_BRANCH,
		Plugin::BUILD_DESCRIBE,
		Plugin::BUILD_HASH.empty() ? "unknown" : Plugin::BUILD_HASH,
		Plugin::BUILD_DIRTY ? " (dirty)" : "");
	// Every write_call/write_branch stub (14 bytes) comes from this block; 1 KiB ran out at about 73 hooks. DCLF's
	// switch events take about 400 bytes of it for their patched stores' stubs.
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
	// The test runner's milestones (kPostPostLoad's comes after the features').
	if (message->type != SKSE::MessagingInterface::kPostPostLoad)
		Testing::OnSkseMessage(message->type);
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
			// Every SKSE plugin is loaded: the other mods CS works around.
			Compat::Detect();
			// Every plugin is loaded: SceneWriterFramework's copies elect the one that patches the engine's scene writers.
			if (errors.empty() && globals::features::drawcallLimitFix.loaded)
				globals::features::drawcallLimitFix.PostLoad();
			break;
		}
	case SKSE::MessagingInterface::kPostPostLoad:
		{
			if (errors.empty()) {
				// Tripwire handles: self-test and report only (CS_ORG_TRIPWIRE_SELFTEST, CS_ORG_TRIPWIRE_LOG); no engine hooks.
				RenderGraph::Engine::Tripwire::Start();
				// uProf profiling windows (CS_UPROF_WINDOW); nothing unless the switch names a zone.
				UProfWindow::Install();
				// The render graph's test commands (org:). Not in Release builds.
				RenderGraph::TestSupport::Install();
				Deferred::Hooks::Install();
				Hooks::Install();
				Util::EditorIDCache::Install();
				EngineFix::InstallOnPostPostLoadFixes();
				FrameAnnotations::OnPostPostLoad();

				globals::state->flatWorldMapLoaded = Compat::IsLoaded(Compat::Mod::FlatMapMarkers);
				if (globals::state->flatWorldMapLoaded)
					logger::info("FlatMapMarkersSSE detected, treating the world map as flat art");

				auto shaderCache = globals::shaderCache;

				// The shared wind is a service, not a feature: its capture runs whatever features are loaded.
				Snapshot::RegisterCapture(&Wind::Capture);

				// The diagnostic capture, whatever features load: a capture of a session one could not start is the most useful.
				Diagnostics::Sections::Install();
				DrawcallLimitFix::InstallCaptureSections();
				Testing::CaptureTest::Install();

				// Run feature PostPostLoad() first so features can disable themselves if needed
				Feature::ForEachLoadedFeature("PostPostLoad", [](Feature* feature) { feature->PostPostLoad(); });
				RenderGraph::Engine::Native::RenderThread::InstallFrameCamera();
				Compat::ImprovedCamera::Install();
				// Mods whose scene writes DCLF's mirror would miss, once DCLF subscribed to SceneWriterFramework.
				if (globals::features::drawcallLimitFix.loaded)
					Compat::SimpleDualSheath::Install();
				// Native and guest mode draw the world through DCLF, so a DCLF that did not load is a startup error there.
				if (!globals::features::drawcallLimitFix.loaded)
					RenderGraph::Engine::Native::RequireDclf("its feature did not load (see its line above)");
				// The test runner, once DCLF's switches and commands are registered.
				Testing::OnSkseMessage(message->type);

				if (shaderCache->UseFileWatcher())
					shaderCache->StartFileWatcher();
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
				// Catch d3dx9 math importers that loaded after our plugin-load sweep.
				D3DX9MathUpgrade::Sweep("data loaded");
				RenderGraph::Engine::Native::ReportEngineFields("game data loaded");
				// Code off the main thread reads which menus are open from these flags, never the UI's menu map.
				Util::MenuState::Watch();
				globals::OnDataLoaded();
				// The render thread's watchdog, from the first Present after the data loaded (HangWatchdog.h).
				HangWatchdog::Start();
				Scheduling::EngineThreads::RaiseServingThread();
				Scheduling::EngineJobs::LogEngineState();
				Simulation::Lane::OnDataLoaded();
				Diagnostics::RefWatch::Install();
				Simulation::Physics::OnDataLoaded();
				UnifiedPresetCatalog::GetSingleton().ShowBaselineConflicts();
				EngineFix::InstallOnDataLoadedFixes();
				FrameAnnotations::OnDataLoaded();

				auto shaderCache = globals::shaderCache;
				shaderCache->menuLoaded = true;

				while (shaderCache->IsCompiling() && !shaderCache->backgroundCompilation && !globals::game::quitGame) {
					std::this_thread::sleep_for(100ms);
				}

				// DCLF's startup pipeline step, once the shader compile has put the stages in the store. The main menu does not wait
				// for it: its builds go on in the background, and a load holds its world until the step ends (DCLF's load hold).
				if (!globals::game::quitGame)
					globals::features::drawcallLimitFix.StartPipelinePrecompile();

				if (globals::game::quitGame) {
					logger::info("Game was closed, skipping feature DataLoaded methods");
					break;
				}

				Feature::ForEachLoadedFeature("DataLoaded", [](Feature* feature) { feature->DataLoaded(); });
				// Last, so its call-site zones chain onto every hook already written at those sites.
				EngineZones::Install();

				NativeMenu::Register();
			}

			break;
		}
	case SKSE::MessagingInterface::kPostLoadGame:
		{
			AdvancedSettingsRenderer::ResetDevelopmentConditionsState();
			if (errors.empty())
				Feature::ForEachLoadedFeature("GameLoaded", [](Feature* feature) { feature->GameLoaded(); });
			GpuCounters::Trace::OnGameLoaded();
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

	// Initialize i18n system (loads English fallback and discovers available locales)
	I18n::GetSingleton()->Init();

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

	if (!LoadLibrary(L"Data/SKSE/Plugins/EngineFixes.dll")) {
		pushMissingDllError(stl::utf16_to_utf8(L"Data/SKSE/Plugins/EngineFixes.dll").value_or("<unicode conversion error>"s));
	}

	// Empty RequiredDLLs array, if necessary we can add a dll here in the future without needing to modify the plugin loading logic.
	const std::array<LPCWSTR, 0> requiredDLLs{};

	for (const auto dll : requiredDLLs) {
		if (!LoadLibrary(dll)) {
			pushMissingDllError(stl::utf16_to_utf8(dll).value_or("<unicode conversion error>"s));
		}
	}

	if (errors.empty()) {
		// RenderDoc patches the D3D imports, so load it before capturing the IAT originals.
		globals::features::renderDoc.Load();
		Hooks::InstallEarlyHooks();
		// Test builds: stand-ins for other plugins' hooks, written before CS's own (CS_TEST_CHAIN_HOOK).
		Testing::ChainHookTest::Install();
		// Test builds: a stand-in for a plugin that draws under the main menu's movie (CS_TEST_MENU_UNDERLAY).
		Testing::MenuUnderlay::Install();
		// Test runs: the test commands' engine hooks.
		Testing::InstallCommandHooks();
		// Before Main's init makes the JobThreads, so every job list is counted from its first Begin.
		Scheduling::EngineJobs::Install();
		// With the simulation lane or without it, as the setting says.
		Simulation::Install();
		Simulation::Publication::Install();
		DrawcallLimitFix::InstallPublishers();
		logger::info("Calling feature Load methods");
		Feature::ForEachLoadedFeature("Load", [](Feature* feature) { feature->Load(); });
	}

	return true;
}
