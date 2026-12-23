// The feature shell: install, the engine hook thunks and their installation, the menu toggle and the settings UI.
// Lifecycle points forward to Draws/FrameDriver on the render thread.
#include "DrawcallLimitFix.h"
#include "DrawcallLimitFix/Diagnostics/Capture/CaptureSections.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PrecipitationOcclusion.h"
#include "Snapshot/Publication.h"

#include "Deferred.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "DrawcallLimitFix/Diagnostics/Scene/FrameAudit.h"
#include "DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "SceneRenderer/Handoff/EntryOwnership.h"
#include "SceneRenderer/Render/CameraCuts.h"
#include "SceneRenderer/Shading/MaterialSources.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "DrawcallLimitFix/Diagnostics/Install.h"
#include "DrawcallLimitFix/Diagnostics/PlayerParity.h"
#include "DrawcallLimitFix/Diagnostics/Reports/FrameSummary.h"
#include "DrawcallLimitFix/Diagnostics/TelemetryProfile.h"
#include "DrawcallLimitFix/Diagnostics/TestHarness.h"
#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/EngineAccess/RenderThreadBudget.h"
#include "SceneRenderer/EngineAccess/ShellState.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "SceneRenderer/Gpu/Pipelines/DeclaredTargets.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "Features/DrawcallLimitFix/Features/HiddenNodes/HiddenNodes.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/FrameTicket.h"
#include "SceneRenderer/Runtime/SceneScheduler.h"
#include "Features/DrawcallLimitFix/Features/FeatureList.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LocalShadowLights.h"
#include "Utils/NativeHooks.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "Features/DrawcallLimitFix/Schedule/Schedule.h"
#include "Features/Skylighting.h"
#include "HangWatchdog.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/CaptureControls.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Native/Native.h"
#include "Features/DrawcallLimitFix/Native/RenderDepth.h"
#include "RenderGraph/Native/RenderScene.h"
#include "RenderGraph/Native/SceneClient.h"
#include "SceneRenderer/Render/Passes/CommandRanges.h"
#include "RemoteControl/GpuCounters.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "ShaderCache.h"
#include "Snapshot/CopyGroup.h"
#include "TextureStreaming/Streamer.h"

#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "Snapshot/ShadowCameras.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Render/Snapshot/ViewBatches.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/Settings/Switches.h"
#include "RenderGraph/MemoryWindow.h"
#include "RenderGraph/ScheduleWindow.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "State.h"
#include "SceneRenderer/EngineAccess/Capture/ConstantMirror.h"

#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"

#include <ORGModuleServices/BackingPool.h>

namespace
{
	// Every engine hook and offset is an Engine::Offset. Site positions inside functions are only checked against SE 1.5.97, AE 1.6.1170
	// and AE 1.7.104, and another build may move them. SceneWriterFramework has tables for the same three.
	bool SupportedGame()
	{
		return SceneRenderer::Engine::Supported();
	}

	// The render graph's frame and native frame call DCLF, and DCLF's draws call GpuCounters, through these, set before any frame runs.
	[[maybe_unused]] const bool clientHooksSet = [] {
		SceneRenderer::Draws::CommandRanges::hooks = { .active = &GpuCounters::CommandBufferRangesActive,
			.push = &GpuCounters::PushCommandBufferRange,
			.pop = &GpuCounters::PopCommandBufferRange };
		RenderGraph::Frame::Driver::wantsWideBackground = [] {
			return globals::features::drawcallLimitFix.loaded && globals::features::drawcallLimitFix.WantsWideBackground();
		};
		RenderGraph::Engine::Native::sceneClient = {
			.gameHalfStart = [] { globals::features::drawcallLimitFix.OnNativeGameHalfStart(); },
			.gameTicket = [] { return globals::features::drawcallLimitFix.NativeGameTicket(); },
			.gameHalfEnd = [] { globals::features::drawcallLimitFix.OnNativeGameHalfEnd(); },
			.capturePlainLights = [](const Snapshot::FrameSnapshot& a_snapshot) -> std::shared_ptr<const void> {
				return DCLF::LocalShadowLights::CapturePlainLights(&a_snapshot);
			},
			.adoptPlainLights = [](std::shared_ptr<const void> a_lights) {
				DCLF::LocalShadowLights::AdoptPlainLights(std::static_pointer_cast<const DCLF::PlainLights>(std::move(a_lights)));
			},
			.beginRenderHalf = [] { globals::features::drawcallLimitFix.BeginNativeRenderHalf(); },
			.depthPassDrawn = [] { globals::features::drawcallLimitFix.DepthPassDrawn(); },
			.ticketSuperseded = [](const std::shared_ptr<const void>& a_old, const std::shared_ptr<const void>& a_fresh) {
				globals::features::drawcallLimitFix.NativeTicketSuperseded(a_old, a_fresh);
			},
			.expectTicket = [](std::shared_ptr<const void> a_ticket) { globals::features::drawcallLimitFix.ExpectNativeTicket(std::move(a_ticket)); },
		};
		return true;
	}();
}

void DrawcallLimitFix::PostLoad()
{
	// SceneWriterFramework's election, only when PostPostLoad will install. Without CS's, the engine's stores stay unpatched unless another plugin's SWF elects.
	if (SupportedGame() && RenderGraph::Engine::GraphMode() && SceneRenderer::SwitchValue(SceneRenderer::Switch::Dclf) != "0")
		SceneRenderer::SceneWriter::Elect();
}

namespace
{
	/** @brief The main menu opening ends the world, as a quit to it does: DCLF lets go of its last world scene. */
	class MainMenuSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (a_event && a_event->opening && a_event->menuName == RE::MainMenu::MENU_NAME) {
				// Loads captured and not attached hold references on their 3D, and no world update attaches or expires them now.
				SceneRenderer::LoadedCapture::Clear();
				SceneRenderer::FrameDriver::Get().LeaveWorld();
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};
}

void DrawcallLimitFix::DataLoaded()
{
	if (installed)
		if (auto* ui = RE::UI::GetSingleton()) {
			static MainMenuSink sink;
			ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&sink);
		}
	// Patches another plugin rewrote after SWF's install, each logged with its module, kept for the menu.
	SceneRenderer::SceneWriter::CheckIntegrity();
	SceneRenderer::DeclaredTargets::InitShadows();
	DCLF::Features::HiddenNodes::InstallHairVisibility();
}

void DrawcallLimitFix::GameReset()
{
	SceneRenderer::LoadedCapture::Clear();
	// A load or a new game ends the world that was loaded. The old scene goes before the new world's cells come.
	if (installed)
		SceneRenderer::FrameDriver::Get().LeaveWorld();
}

void DrawcallLimitFix::PreparePipelineStages()
{
	if (installed && RenderGraphRuntime::Get().IsActive())
		SceneRenderer::DrawPipelines::Get().PrepareStages();
}

void DrawcallLimitFix::StartPipelinePrecompile()
{
	if (!installed || !RenderGraphRuntime::Get().IsActive())
		return;
	// The shadow keys need the shadow map format and the Utility shader, which exist once the data has loaded. DataLoaded's
	// later call then does nothing.
	SceneRenderer::DeclaredTargets::InitShadows();
	SceneRenderer::DrawPipelines::Get().StartPrecompile();
}

DrawcallLimitFix::PipelinePrecompileProgress DrawcallLimitFix::GetPipelinePrecompileProgress() const
{
	if (!installed)
		return {};
	const auto progress = SceneRenderer::DrawPipelines::Get().GetPrecompileProgress();
	return { progress.pending, progress.total, progress.finished, progress.failed, progress.preparing, progress.stages, progress.stagesFinished };
}

DrawcallLimitFix::PlayPipelineProgress DrawcallLimitFix::GetPlayPipelineProgress() const
{
	if (!installed)
		return {};
	const auto progress = SceneRenderer::GetForegroundBuildProgress();
	return { progress.active, progress.total, progress.finished, progress.seconds };
}

SceneRenderer::Api::RaySceneAccess DrawcallLimitFix::GetRayScene()
{
	return globals::features::drawcallLimitFix.installed ? DCLF::Features::RayScene::Access() : SceneRenderer::Api::RaySceneAccess{};
}

DrawcallLimitFix::PluginLocalMaps DrawcallLimitFix::GetPluginLocalMaps()
{
	const auto costs = DCLF::Features::MenuViews::Scenes::Native::PluginLocalMapCosts();
	return { costs.asked, costs.drawn, costs.gameUs, costs.renderUs };
}

bool DrawcallLimitFix::WantsWideBackground() const
{
	return installed && (SceneRenderer::LoadHold::PresentsHeld() || SceneRenderer::GetForegroundBuildProgress().active);
}

namespace
{
	// The scene writer framework's provider, its families and the integrity check's findings (the menu).
	void DrawSceneWriterPanel()
	{
		if (!ImGui::TreeNodeEx(T("feature.dclf.scene_writer.title", "Scene writer framework")))
			return;
		ImGui::TextWrapped(T("feature.dclf.scene_writer.provider", "Provider: %s"), SceneRenderer::SceneWriter::ProviderLine().c_str());
		ImGui::TextWrapped(T("feature.dclf.scene_writer.families", "Hook families: %s"), SceneRenderer::SceneWriter::CapsLine().c_str());
		const auto& changes = SceneRenderer::SceneWriter::IntegrityChanges();
		if (!SceneRenderer::SceneWriter::IntegrityChecked())
			ImGui::TextUnformatted(T("feature.dclf.scene_writer.integrity_pending", "Integrity: not checked yet (it runs once the game's data has loaded)."));
		else if (changes.empty())
			ImGui::TextUnformatted(T("feature.dclf.scene_writer.integrity_ok", "Integrity: every patch is as installed."));
		else {
			ImGui::TextWrapped(T("feature.dclf.scene_writer.integrity_changed",
				"Integrity: %zu patch(es) rewritten by another plugin after install. A later hook that calls on still reaches SWF's; "
				"one that does not hides those writes from DCLF."),
				changes.size());
			for (const auto& change : changes)
				ImGui::BulletText(T("feature.dclf.scene_writer.integrity_change", "%s +0x%x: now leads to %s"), change.family.c_str(), change.offset, change.module.empty() ? T("feature.dclf.scene_writer.no_module", "no module") : change.module.c_str());
		}
		ImGui::TreePop();
	}
}

void DrawcallLimitFix::PostPostLoad()
{
	SceneRenderer::SceneWriter::Connect();
	if (!SupportedGame()) {
		const auto game = REL::Module::get().version();
		unavailableReason = fmt::format("DCLF supports Skyrim SE 1.5.97, AE 1.6.1170 and AE 1.7.104 only (this game is {})", game.string("."));
		logger::info("[DCLF] {}; the game renders natively", unavailableReason);
		RenderGraph::Engine::Native::RequireDclf(unavailableReason);
		return;
	}
	// DCLF draws only through the render graph. In plain D3D11 mode (CS_ORG=0) it is not installed.
	if (!RenderGraph::Engine::GraphMode()) {
		unavailableReason = "DCLF draws only through the render graph, and this session runs without it";
		logger::info("[DCLF] not installed: the session runs without the render graph; the game renders natively");
		return;
	}
	// CS_DCLF=0 is the baseline, with nothing installed. Unset means on. Graph mode fails at its switch check before this.
	if (SceneRenderer::SwitchValue(SceneRenderer::Switch::Dclf) == "0") {
		logger::info("[DCLF] CS_DCLF=0; the feature stays off and the game renders natively");
		return;
	}
	// The patch sites DCLF cannot run without, checked before any hook is written. Another plugin's patch at one leaves the game
	// native rather than half hooked. Optional sites warn and skip at their own install.
	if (const auto missing = SceneRenderer::SceneWriter::MissingReason(); !missing.empty()) {
		unavailableReason = missing;
		logger::warn("[DCLF] {}; the game renders natively", unavailableReason);
		RenderGraph::Engine::Native::RequireDclf(unavailableReason);
		return;
	}
	// Every site DCLF's hooks write. A chained hook needs a CALL there (a skipping one the engine's target or another plugin's hook), and an
	// inline patch needs the engine's own bytes.
	// A conflict leaves the game native rather than half hooked.
	Hooks::Preflight();
	SceneRenderer::Extensions::PreflightFeatures(DCLF::Features::List());
	if (const auto conflicts = SceneRenderer::HookSites::Conflicts(); !conflicts.empty()) {
		unavailableReason = fmt::format("its hooks conflict with another plugin's ({})", conflicts);
		logger::error("[DCLF] {}; DCLF stays off and the game renders natively", unavailableReason);
		RenderGraph::Engine::Native::RequireDclf(unavailableReason);
		return;
	}
	logger::info("[DCLF] hook preflight: {} sites checked, no conflicts", SceneRenderer::HookSites::Checked());
	SceneRenderer::SceneTracker::Get().Install();
	SceneRenderer::Scene::InstallSceneEvents();
	// After every load, the loading menu stays up until DCLF draws the load's objects.
	SceneRenderer::LoadHold::Install();
	// The features' early engine hooks, which must go in before DCLF's own engine side reads what they change,
	// then the observers this run's switches ask for. All before DCLF's threads start.
	SceneRenderer::Extensions::InstallEarlyHooks(DCLF::Features::List());
	DCLF::Diagnostics::Install();
	SceneRenderer::MaterialWrites::Install();
	// Built now, so the render thread's first frame does not pay for it.
	(void)SceneRenderer::MaterialSources::FramePSFloats();
	(void)SceneRenderer::MaterialSources::FrameVSFloats();
	SceneRenderer::EntryOwnership::Get().Install();
	// The features' extension points and engine hooks, then the integrations'. Registered before DCLF's threads start and read-only after.
	SceneRenderer::Extensions::InstallFeatures(DCLF::Features::List(), DCLF::Integrations::List(), DCLF::Schedule::Frame());
	// DCLF's scene is a fragment source of the frame revision, like any other client. Its segments become lane-only build epochs
	// when the render graph initializes.
	SceneRenderer::RegisterSceneSource();
	// The schedule's epoch orders, handed to the render graph before it initializes.
	{
		const auto& orders = SceneRenderer::Extensions::ScheduledFrameOrders();
		RenderGraphRuntime::ConfigureFrame({ orders.epochOrder, orders.revisionEpochs });
	}
	// DCLF's threads and state graph, before the first frame dispatches a job.
	(void)SceneRenderer::SceneScheduler::Graph();
	Hooks::Install();
	installed = true;
	// DCLF's test commands and waits exist only when it installs.
	DCLF::RegisterTestCommands();
	// The menu's saved toggles, now that every toggle is seeded. Set switches win.
	ApplySavedSettings();
	// The coordinator's pump, from now on woken by its producers. Its passes only apply events until the first frame runs DCLF.
	SceneRenderer::Scene::Coordinator::Get().SetScenePassMode(false);
	SceneRenderer::Scene::Coordinator::Get().StartScenePump();
	// Log the switches this process actually sees, once, since a silent log looks the same as a switch that never reached the game.
	logger::info("[DCLF] switches: {}", SceneRenderer::SwitchSummary());
	if (const auto reduced = SceneRenderer::ReducedFeatures(); reduced.empty())
		logger::info("[DCLF] featureset: full (every feature on)");
	else
		logger::warn("[DCLF] featureset: REDUCED by {}; this run does not exercise DCLF's full featureset", reduced);
	// A hook that passed preflight but failed to attach. The others are already written, and graph mode needs DCLF, so this is fatal.
	if (const auto failed = SceneRenderer::HookSites::Conflicts(); !failed.empty()) {
		unavailableReason = fmt::format("its hooks did not all install ({})", failed);
		logger::error("[DCLF] {}", unavailableReason);
		RenderGraph::Engine::Native::RequireDclf(unavailableReason);
	}
}

void DrawcallLimitFix::SetupResources()
{
	// On D3D12 native mode DCLF draws with pulled builds and plain indirect draws only. Anything without a D3D12 port is turned off
	// by the switches native mode sets, each named in its log line.
	const bool d3d12 = ::RenderGraph::Backend::IsD3D12();
	if (installed && RenderGraphRuntime::Get().IsActive())
		SceneRenderer::ShaderPrograms::Get().StartPrecompile();
	// Runs right after the render graph tried to adopt DXVK's device. The hooks went in before any device existed.
	// Without the graph or indirect pipelines there is nothing to draw with, and graph mode needs DCLF, so that is fatal.
	if (!installed)
		return;
	auto& graph = RenderGraphRuntime::Get();
	if (!graph.IsActive())
		unavailableReason = graph.GetDisabledReason();
	else if (!graph.Host())
		unavailableReason = "the render graph has no host";
	else if (!SceneRenderer::DrawPipelines::Get().Enabled())
		unavailableReason = "the GPU or driver lacks the indirect pipelines DCLF draws with (see the [DCLF] Indirect pipelines line)";
	if (!unavailableReason.empty()) {
		logger::error("[DCLF] {}", unavailableReason);
		RenderGraph::Engine::Native::RequireDclf(unavailableReason);
		RenderGraph::Fatal("Drawcall Limit Fix", unavailableReason);
	}
	// The device's indirect-command features, read once at DrawPipelines' setup, decide plain draws on D3D12. No switch is set for it.
	if (d3d12)
		logger::info("[DCLF] D3D12: on, the GPU pipeline; colour draws with {}",
			SceneRenderer::DrawPipelines::Get().DeviceGenerated() ? "device-generated commands" : "plain indirect draws (the device has no pipeline sets)");
	// The frame-time setups read these, so CS's setup join builds them before the first frame.
	SceneRenderer::SetupPrograms::Queue();
}

void DrawcallLimitFix::BeforePresent()
{
	if (installed)
		SceneRenderer::FrameDriver::Get().BeforePresent();
}

void DrawcallLimitFix::Reset()
{
	// The telemetry profile's frame (with DCLF on or off).
	DCLF::Diagnostics::TelemetryFrame();
	// Every Present, menus included. The coordinator's queues hold references to attached subtrees and must not grow while the world is not rendered.
	if (!installed)
		return;
	{
		SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::Present);
		SceneRenderer::FrameDriver::Get().EndFrame();
	}
	SceneRenderer::RenderThreadBudget::Get().EndFrame();
}

Feature::BootToggleLock DrawcallLimitFix::GetBootToggleLock() const
{
	if (!RenderGraph::Engine::GraphMode())
		return {};
	return { T("feature.dclf.graph_mode_locked", "Locked by the render graph"),
		T("feature.dclf.graph_mode_locked_tooltip",
			"The render graph draws the world through Drawcall Limit Fix, so it cannot be turned off while the game runs. "
			"A change saved in the settings applies at the next launch.") };
}

bool DrawcallLimitFix::ToggleAtBootSetting()
{
	if (GetBootToggleLock().note) {
		logger::info("[DCLF] the on/off toggle is locked in graph mode; nothing changed");
		return globals::state->IsFeatureDisabled(GetShortName());
	}
	return Feature::ToggleAtBootSetting();
}

void DrawcallLimitFix::Hooks::Main_Update_Entry::thunk(void* a_stages)
{
	NativeHooks::Fired<Main_Update_Entry>();
	func(a_stages);
	if (globals::features::drawcallLimitFix.installed) {
		SceneRenderer::EntryOwnership::Get().AtUpdateEntry();
		SceneRenderer::Scene::FrameView::Get().DropLeftWorldDeltas();
	}
}

std::int64_t DrawcallLimitFix::Hooks::Main_Draw_Early::thunk(void*)
{
	NativeHooks::Fired<Main_Draw_Early>();
	// Main::SetupSunAndSky's game half ran in the capture (Native/WaterEffects.h). The water work the capture queued is drawn here, where
	// Main::Draw would have called RenderWaterEffects: nothing in between draws.
	// A routed update's game half (Native::Scene::PrepareFrame) makes DCLF's ticket only: its render half and the water work run at the
	// render's start (Native::Scene::RecordFrame).
	namespace Water = RenderGraph::Engine::Native::WaterEffects;
	if (RenderGraph::Engine::Native::Scene::InGameHalf()) {
		if (globals::features::drawcallLimitFix.installed)
			SceneRenderer::FrameDriver::Get().SceneGameStart();
	} else {
		globals::features::drawcallLimitFix.BeginSceneFrame();
		Water::Render();
	}
	return static_cast<std::int64_t>(Water::SunAndSkyResult());
}

void DrawcallLimitFix::BeginSceneFrame()
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::SceneFrame);
	WatchScenePump();
	SceneRenderer::FrameDriver::Get().SceneFrameStart();
}

void DrawcallLimitFix::WatchScenePump()
{
	// Every game frame posts its inputs to the scene pump, and a pass for them ends a frame or two behind. Inputs left with no pass ending
	// for long means the pump stopped, so the builder would never publish again. That is fatal. The lag is measured from the newest
	// posted step, not the render's: a repeated render (native while the game is paused or unfocused) takes a scene step of its own but
	// posts nothing, so it owes no pass. The bound is time, not frames, and leaves room for a slow pass at a load.
	constexpr auto kLagTime = std::chrono::seconds(30);
	const auto frame = SceneRenderer::Scene::FrameView::Get().PostedStep();
	const auto done = SceneRenderer::IndirectDraws::Get().ScenePassDoneFrame();
	std::string reason;
	if (frame > done) {
		const auto now = std::chrono::steady_clock::now();
		if (!std::exchange(pumpLagging, true) || std::exchange(pumpLagDone, done) != done)
			pumpLagSince = now;
		else if (now - pumpLagSince > kLagTime)
			reason = fmt::format("no scene pass has ended for {:.0f} s (the last for frame {}, inputs posted for frame {})", std::chrono::duration<double>(now - pumpLagSince).count(), done, frame);
	} else
		pumpLagging = false;
	if (reason.empty())
		return;
	// Graph mode draws the world through DCLF, so it cannot hand drawing back. Before failing, a hang report: every thread's stack,
	// the running pass's first, and a minidump, so a stopped pump shows whether a pass is stuck, the lane lost its wake or no worker ran it.
	logger::error("[DCLF] {}", reason);
	const auto pump = SceneRenderer::Scene::Coordinator::Get().DescribeScenePump();
	logger::error("[DCLF] {}", pump.text);
	HangWatchdog::WriteReport(fmt::format("DCLF: {}", reason), pump.passThread);
	RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{}. Graph mode draws the world through DCLF, so it cannot switch off", reason));
}

void DrawcallLimitFix::BeforeShadowMaps()
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::BeforeShadowMaps);
	if (!installed)
		return;
	// The render half covers its game half's shadow view list before anything reads it.
	DCLF::Features::Shadows::Native::AdoptShadowViews();
	SceneRenderer::FrameDriver::Get().BeforeShadowMaps();
}

void DrawcallLimitFix::AfterShadowMaps()
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::AfterShadowMaps);
	if (installed)
		SceneRenderer::FrameDriver::Get().AfterShadowMaps();
}

void DrawcallLimitFix::EarlyPrepass()
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::EarlyPrepass);
	if (installed)
		SceneRenderer::FrameDriver::Get().EarlyPrepass();
}

bool DrawcallLimitFix::OcclusionReady(OcclusionMap a_map)
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::Occlusion);
	static_assert(kSkyOcclusion == static_cast<std::uint32_t>(SceneRenderer::Api::OcclusionMap::Sky) &&
				  kPrecipitationOcclusion == static_cast<std::uint32_t>(SceneRenderer::Api::OcclusionMap::Precipitation));
	return installed && SceneRenderer::FrameDriver::Get().OcclusionReady(a_map);
}

bool DrawcallLimitFix::OcclusionDrawn(OcclusionMap a_map)
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::Occlusion);
	return installed && SceneRenderer::FrameDriver::Get().OcclusionDrawn(a_map);
}

bool DrawcallLimitFix::LoadHoldsPresents() const
{
	return installed && SceneRenderer::LoadHold::PresentsHeld();
}

void DrawcallLimitFix::OcclusionView(OcclusionMap a_map)
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::Occlusion);
	// The map's camera, from its entry.
	const auto& map = SceneRenderer::Extensions::OcclusionMapOf(a_map);
	if (!installed || !map.camera)
		return;
	SceneRenderer::Api::OcclusionCamera camera;
	map.camera(camera);
	if (!camera.valid)
		return;
	SceneRenderer::IndirectDraws::Get().OcclusionView(a_map, camera.world, camera.frustum, camera.port);
}

namespace
{
	/** @brief Whether the engine would render the precipitation mask this update, from the capture. */
	bool EngineMask()
	{
		const auto* block = Snapshot::PrecipitationOcclusion::Current();
		return block && block->engineMask && block->mask.valid;
	}
}

void DrawcallLimitFix::RenderPrecipitationAtShadowMaps()
{
	// Skylighting sets up the maps when loaded.
	if (globals::features::skylighting.loaded || !globals::shaderCache->IsEnabled())
		return;
	// The capture placed the mask's camera and set the rain emitter's projection, so only DCLF's view is left to set up.
	if (EngineMask() && OcclusionReady(kPrecipitationOcclusion))
		OcclusionView(kPrecipitationOcclusion);
}

void DrawcallLimitFix::Hooks::Main_Precipitation_RenderOcclusion::thunk()
{
	NativeHooks::Fired<Main_Precipitation_RenderOcclusion>();
	if (EngineMask())
		(void)globals::features::drawcallLimitFix.OcclusionDrawn(kPrecipitationOcclusion);
}

void DrawcallLimitFix::Prepass()
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::Prepass);
	if (installed)
		SceneRenderer::FrameDriver::Get().Prepass();
}

void DrawcallLimitFix::Hooks::Main_RenderDepth::thunk(bool a_firstPerson, bool a_a2)
{
	NativeHooks::Fired<Main_RenderDepth>();
	auto& passes = SceneRenderer::ShellState::Passes();
	passes.inDepthPass = true;
	// CS's frame does Main::RenderDepth's work itself; the engine's function is not entered.
	RenderGraph::Engine::Native::RenderDepth(a_firstPerson, a_a2);
	passes.inDepthPass = false;
}

void DrawcallLimitFix::DepthPassDrawn()
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::ZPrepass);
	// The world's depth draws are done and its camera is still current. The kPOST_ZPREPASS_COPY at the end of the pass will include
	// DCLF's objects, and first-person depth goes in after the world's as it does natively, so nothing needs refreshing.
	SceneRenderer::FrameDriver::Get().DepthCommitted();
}

namespace
{
	// Hooks::Install's sites. Preflight checks the same ones.
	std::uintptr_t DepthPassSite() { return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x395, 0x395, 0x3B3); }
	std::uintptr_t ScenePhaseSite() { return REL::RelocationID(35560, 36559).address() + 0xD3; }
	std::uintptr_t PrecipitationMaskSite() { return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x3A1, 0x3A1, 0x3BF); }
}

void DrawcallLimitFix::Hooks::Preflight()
{
	// Chained, so another plugin's target, such as Terrain Blending's or ShadowBoost's, runs before or around DCLF's thunk. The depth
	// pass and the first call are skipped on native paths, and a hook there with them.
	// DCLF cannot run without any of these: the depth pass, the frame's start, and Main::Update's entry.
	SceneRenderer::HookSites::RequireSkippingCall("Main::Draw's depth pass call", DepthPassSite(), "in graph mode");
	SceneRenderer::HookSites::RequireSkippingCall("Main::Draw's first call", ScenePhaseSite(), "in graph mode");
	// On frames DCLF drew the mask the engine's call is skipped, and any hook another plugin put there with it. Skylighting, which
	// drives the mask itself, takes the call instead.
	if (!globals::features::skylighting.loaded)
		SceneRenderer::HookSites::RequireSkippingCall("Main::Draw's precipitation mask call", PrecipitationMaskSite(), "on frames DCLF drew the mask");
}

void DrawcallLimitFix::Hooks::Install()
{
	// The main camera's depth pass, hooked where Terrain Blending hooks it.
	stl::write_thunk_call<Main_RenderDepth>(DepthPassSite());
	stl::write_thunk_call<Main_Draw_Early>(ScenePhaseSite());
	NativeHooks::Reached<Main_RenderDepth, Main_Draw_Early, Main_Update_Entry>();
	logger::info("[DCLF] scene phase hook installed on Main::Draw");
	// The owned roots' kAccumulated, written at Main::Update's entry. The hook is a detour on the function Main::Update's first
	// call goes to, which has no other caller, so a plugin's hook on the call itself (ShadowBoost's, .NET Script Framework's frame
	// event, which rewrites the call into a jump) stays outside it.
	// Without this hook nothing takes the decoder's write lists, which stalls the retirement chain and keeps every released engine reference.
	stl::detour_thunk<Main_Update_Entry>(REL::Offset(SceneRenderer::Engine::Address::kStagesReset).address());
	if (!Main_Update_Entry::func.address())
		RenderGraph::Fatal("Drawcall Limit Fix", "Main::Update's first call's function could not be detoured");
	// The engine's precipitation mask, without Skylighting, which hooks the same call and drives the mask itself.
	if (!globals::features::skylighting.loaded) {
		stl::write_thunk_call<Main_Precipitation_RenderOcclusion>(PrecipitationMaskSite());
		NativeHooks::Reached<Main_Precipitation_RenderOcclusion>();
		logger::info("[DCLF] precipitation mask hook installed on Main::Draw (without Skylighting)");
	}
	// The game update is over at its capture, so a detach still waiting for a re-attach is a removal. Pushed on the game thread.
	Snapshot::RegisterCapture([](Snapshot::Builder&) { SceneRenderer::SceneTracker::Get().PushHeldDetaches(); });
	// Native: the water port's game values, after the water update the capture ran.
	Snapshot::RegisterCapture(&DCLF::Features::Water::Port::CaptureGame);
	// A world update the cadence renders no frame for still makes its frame-start ticket, which then retires unused.
	Snapshot::RegisterUnrenderedUpdate([](const Snapshot::FrameSnapshot& a_snapshot) {
		if (globals::features::drawcallLimitFix.installed && a_snapshot.kind == Snapshot::FrameKind::World)
			SceneRenderer::FrameDriver::Get().UnrenderedUpdate(a_snapshot.id);
	});
	// The update's game-side end, after its renders.
	Snapshot::RegisterUpdateEnd([](const Snapshot::FrameSnapshot&) {
		if (globals::features::drawcallLimitFix.installed)
			SceneRenderer::FrameDriver::Get().UpdateEnd();
	});
	logger::info("[DCLF] Native pass hooks installed");
}

void DrawcallLimitFix::OnNativeGameHalfStart()
{
	if (installed)
		SceneRenderer::FrameDriver::Get().GameHalfStart();
}

void DrawcallLimitFix::ExpectNativeTicket(std::shared_ptr<const void> a_ticket)
{
	if (installed)
		SceneRenderer::FrameDriver::Get().ExpectTicket(std::static_pointer_cast<const SceneRenderer::FrameTicket>(std::move(a_ticket)));
}

void DrawcallLimitFix::BeginNativeRenderHalf()
{
	if (!installed)
		return;
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::SceneFrame);
	WatchScenePump();
	SceneRenderer::FrameDriver::Get().SceneRenderStart();
	SceneRenderer::CameraCuts::NoteDrawn();
}

std::shared_ptr<const void> DrawcallLimitFix::NativeGameTicket() const
{
	return installed ? SceneRenderer::FrameDriver::Get().GameTicket() : nullptr;
}

void DrawcallLimitFix::NativeTicketSuperseded(const std::shared_ptr<const void>& a_old, const std::shared_ptr<const void>& a_fresh)
{
	if (installed && a_old && a_fresh)
		SceneRenderer::FrameDriver::Get().TicketSuperseded(*static_cast<const SceneRenderer::FrameTicket*>(a_old.get()), *static_cast<const SceneRenderer::FrameTicket*>(a_fresh.get()));
}

void DrawcallLimitFix::OnNativeGameHalfEnd()
{
	if (installed)
		SceneRenderer::FrameDriver::Get().GameHalfEnd();
}

void DrawcallLimitFix::BeforeOpaquePass()
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::BeforeOpaque);
	if (installed)
		SceneRenderer::FrameDriver::Get().BeforeOpaquePass();
}

void DrawcallLimitFix::AfterOpaquePass()
{
	SceneRenderer::RenderThreadBudget::Hook budget(SceneRenderer::RenderThreadBudget::Site::AfterOpaque);
	if (installed)
		SceneRenderer::FrameDriver::Get().AfterOpaquePass();
}

void DrawcallLimitFix::DrawMembranes()
{
	if (installed)
		DCLF::Features::MenuViews::DrawWorldMembranes();
}

#define I18N_KEY_PREFIX "feature.drawcall_limit_fix."
namespace
{
	/** @brief The rule violations a release build kept running past (Frame::Driver::ViolationWarnings), until the game exits. */
	void DrawViolationWarning()
	{
		const auto kinds = RenderGraph::Frame::Driver::ViolationWarnings();
		if (kinds.empty())
			return;
		std::string list;
		for (const auto& kind : kinds)
			list += fmt::format("{}{}", list.empty() ? "" : ", ", kind);
		const auto folder = logger::log_directory();
		const auto& theme = Menu::GetSingleton()->GetTheme();
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextColored(theme.StatusPalette.Warning, "%s",
			T(TKEY("violation_title"), "Community Shaders found a rendering error and kept the game running. Some effects may be missing until you restart."));
		ImGui::TextColored(theme.StatusPalette.Warning, "%s",
			I18n::GetSingleton()->Format(TKEY("violation_kinds"), { { "kinds", list } }, "Error: {kinds}").c_str());
		ImGui::TextColored(theme.StatusPalette.Warning, "%s",
			I18n::GetSingleton()
				->Format(TKEY("violation_logs"), { { "folder", folder ? folder->string() : std::string() } },
					"Please send your logs to the Community Shaders developers: CommunityShaders.log, which also holds the DCLF log, from the SKSE "
					"log folder ({folder}). This warning stays until you exit the game.")
				.c_str());
		ImGui::PopTextWrapPos();
		ImGui::Separator();
	}
}
#undef I18N_KEY_PREFIX

void DrawcallLimitFix::DrawSettings()
{
	DrawViolationWarning();
	if (!unavailableReason.empty()) {
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.55f, 0.3f, 1.0f));
		ImGui::TextUnformatted(T("feature.dclf.not_installed_session", "Not installed this session: everything renders natively."));
		ImGui::PopStyleColor();
		ImGui::TextWrapped(T("feature.dclf.not_installed_reason", "Reason: %s"), unavailableReason.c_str());
		CaptureControls::DrawLink();
		DrawSceneWriterPanel();
		return;
	}
	if (!installed) {
		ImGui::TextUnformatted(T("feature.dclf.not_installed_switch", "Not installed (CS_DCLF=0)."));
		CaptureControls::DrawLink();
		return;
	}
	// Developer tools, under a header a player can leave closed.
	const auto drawTools = [] {
		if (ImGui::Button(T("feature.dclf.tools.reload_shaders", "Reload shaders")))
			RenderGraphRuntime::RequestShaderReload();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.dclf.tools.reload_shaders_tooltip",
				"Builds every live render graph pipeline (DCLF's graphics pipelines, every compute program) again from Data/Shaders as it is now. The "
				"current pipelines draw until every graph is built again with the new ones; one that fails to compile keeps its previous "
				"pipeline (the log names the error)."));
		ImGui::SameLine();
		if (ImGui::Button(T("feature.dclf.tools.schedule", "Render graph schedule")))
			RenderGraphSchedule::OpenWindow();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.dclf.tools.schedule_tooltip",
				"Opens the persistent schedule inspector: each executable's batches per queue, their passes, the barriers before each pass and "
				"every cross-queue wait with its cause. The graph traces its schedule while the window is open."));
		ImGui::SameLine();
		if (ImGui::Button(T("feature.dclf.tools.vram", "VRAM attribution")))
			RenderGraphMemory::OpenWindow();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.dclf.tools.vram_tooltip",
				"Opens VRAM attribution: every D3D11 resource (DXVK's) and render graph resource (DCLF's tables, pools and targets among them) "
				"with its owner and the size of its allocation, reconciled against the driver's heap usage."));
	};
	// The capture to send back comes first, because a problem report needs it.
	CaptureControls::DrawLink();
	DCLF::Diagnostics::PlayerParity::DrawPanel();
	DrawSceneWriterPanel();
	// The live toggles, for A/B comparisons without a restart. A copy of the requested set. An edit is committed below to the
	// toggles' setting, and takes effect with the revision that carries it.
	auto toggles = SceneRenderer::Toggles::Get().Requested();
	if (ImGui::TreeNodeEx(T("feature.dclf.draws.title", "How DCLF draws"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::TextWrapped("%s", T("feature.dclf.draws.intro", "Each takes effect at the next frame, and Save Settings keeps it."));
		int cull = toggles.cullMode;
		if (ImGui::Combo(T("feature.dclf.draws.gpu_culling", "GPU culling"), &cull, "off\0frustum\0frustum + occlusion\0"))
			toggles.cullMode = static_cast<std::uint8_t>(cull);
		// The pipeline choice and the CPU-driven pipeline's options. Save Settings keeps the pipeline choice. The CPU options are seeded by their switches only.
		int pipeline = static_cast<int>(toggles.pipeline);
		if (ImGui::Combo(T("feature.dclf.draws.pipeline", "Pipeline"), &pipeline, "Auto\0GPU-driven\0CPU-driven\0"))
			toggles.pipeline = static_cast<SceneRenderer::Pipeline>(pipeline);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.dclf.draws.pipeline_tooltip",
				"GPU-driven: the draws culled and recorded on the GPU. CPU-driven: culled on DCLF's worker threads and drawn with direct draws "
				"recorded into DXVK's command buffer. Auto draws exteriors GPU-driven and interiors CPU-driven. Takes "
				"effect at the next graph build (entering or leaving an interior builds it); Save Settings keeps it (CS_DCLF_PIPELINE seeds it)."));
		ImGui::Text(T("feature.dclf.draws.now", "Now: %s-driven (%s)"), SceneRenderer::Draws::AttachedGraphConditions().cpuPipeline ? "CPU" : "GPU",
			SceneRenderer::Draws::AttachedGraphConditions().interior ? T("feature.dclf.draws.interior", "interior") : T("feature.dclf.draws.exterior", "exterior"));
		if (SceneRenderer::Draws::GpuPipelineSupported() == SceneRenderer::Draws::GpuPipelineSupport::None)
			ImGui::TextWrapped("%s", T("feature.dclf.draws.cpu_forced", "This GPU or driver has no counted indirect draws: every cell draws CPU-driven."));
		// The CPU-driven pipeline's options, while it draws some kind of cell.
		if (toggles.pipeline != SceneRenderer::Pipeline::Gpu) {
			ImGui::Indent();
			// The combo lists serial then indirect. The toggle stores 0 and 2.
			int record = toggles.cpuRecord == 0 ? 0 : 1;
			if (ImGui::Combo(T("feature.dclf.draws.cpu_recording", "CPU recording"), &record, "serial\0indirect\0"))
				toggles.cpuRecord = static_cast<std::uint8_t>(record == 0 ? 0 : 2);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.dclf.draws.cpu_recording_tooltip",
					"Indirect (default): the workers cull and write each batch's draws into a buffer, and DXVK's CS thread records one indirect draw per pipeline run. "
					"Serial: the workers cull, and DXVK's CS thread records every batch's draws. CS_DCLF_CPU_RECORD seeds it."));
			// Applied when changed, from the next snapshot. Each change rebuilds the view batches.
			int lanes = static_cast<int>(SceneRenderer::Draws::BatchLanes());
			if (ImGui::InputInt(T("feature.dclf.draws.batch_lanes", "Batch lanes"), &lanes, 256, 1024, ImGuiInputTextFlags_EnterReturnsTrue))
				SceneRenderer::Draws::SetBatchLanes(static_cast<std::uint32_t>(std::max(lanes, 8)));
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.dclf.draws.batch_lanes_tooltip",
					"The draws a culled batch holds (a multiple of 8, 8 to 65528; default 4096). More coalesce more draws into each batch; "
					"fewer spread a view's culls over more jobs. Takes effect from the next "
					"scene snapshot; CS_DCLF_CPU_BATCH seeds it."));
			ImGui::Unindent();
		}
		for (const auto& toggle : SceneRenderer::ToggleTable()) {
			if (!toggle.section.empty())
				ImGui::SeparatorText(toggle.section.data());
			if (bool value = SceneRenderer::ToggleValue(toggles, toggle); ImGui::Checkbox(toggle.label, &value))
				SceneRenderer::SetToggleValue(toggles, toggle, value);
			// The tooltip names the toggle's switch, which overrides the saved setting at startup when set.
			if (auto _tt = Util::HoverTooltipWrapper()) {
				if (toggle.tooltip)
					ImGui::TextUnformatted(toggle.tooltip);
				const auto name = SceneRenderer::SwitchName(toggle.seed);
				const auto& seed = SceneRenderer::SwitchValue(toggle.seed);
				ImGui::TextDisabled("%.*s%s", static_cast<int>(name.size()), name.data(), seed.empty() ? "" : fmt::format(" = {} (set: it seeds this toggle, not the saved setting)", seed).c_str());
			}
		}
		// Writing the same set is no event, so this commits only an edit.
		SceneRenderer::Toggles::Get().Commit(toggles, "menu");
		ImGui::TreePop();
	}
	if (!ImGui::TreeNodeEx(T("feature.dclf.advanced", "Advanced")))
		return;
	drawTools();
	if (ImGui::TreeNodeEx(T("feature.dclf.this_frame", "This frame"), ImGuiTreeNodeFlags_DefaultOpen)) {
		// The first line, the active toggles, is long so it wraps. The rest are short.
		const auto lines = DCLF::Reports::FrameSummary();
		for (std::size_t i = 0; i < lines.size(); ++i) {
			if (i == 0)
				ImGui::TextWrapped("%s", lines[i].c_str());
			else
				ImGui::TextUnformatted(lines[i].c_str());
		}
		ImGui::TreePop();
	}
	ImGui::TreePop();
}

void DrawcallLimitFix::SaveSettings(json& o_json)
{
	// Not installed, so nothing was seeded and what was loaded is kept as is.
	if (!installed) {
		o_json = savedSettings;
		return;
	}
	const auto& requested = SceneRenderer::Toggles::Get().Requested();
	json toggles = json::object();
	for (const auto& toggle : SceneRenderer::ToggleTable())
		toggles[std::string(toggle.name)] = SceneRenderer::ToggleValue(requested, toggle);
	o_json["Toggles"] = std::move(toggles);
	// Save the cull mode only when not the default, so a later default reaches settings saved before it.
	if (requested.cullMode != SceneRenderer::DefaultCullMode())
		o_json["CullMode"] = requested.cullMode;
	else
		o_json.erase("CullMode");
	o_json["Pipeline"] = std::string(SceneRenderer::PipelineName(requested.pipeline));
	o_json.erase("InteriorPipeline");
	o_json.erase("ExteriorPipeline");
	if constexpr (DCLF::Diagnostics::PlayerParity::kBuilt)
		o_json["CompatibilityMonitor"] = DCLF::Diagnostics::PlayerParity::Requested();
	savedSettings = o_json;
}

void DrawcallLimitFix::LoadSettings(json& o_json)
{
	savedSettings = o_json;
	if (installed)
		ApplySavedSettings();
}

void DrawcallLimitFix::ApplySavedSettings()
{
	if (!savedSettings.is_object())
		return;
	auto requested = SceneRenderer::Toggles::Get().Requested();
	std::string applied;
	if (const auto toggles = savedSettings.find("Toggles"); toggles != savedSettings.end() && toggles->is_object())
		for (const auto& toggle : SceneRenderer::ToggleTable()) {
			const auto& seed = SceneRenderer::SwitchValue(toggle.seed);
			const auto saved = toggles->find(std::string(toggle.name));
			if (!seed.empty() || saved == toggles->end() || !saved->is_boolean() || saved->get<bool>() == SceneRenderer::ToggleValue(requested, toggle))
				continue;
			SceneRenderer::SetToggleValue(requested, toggle, saved->get<bool>());
			applied += fmt::format("{}{} {}", applied.empty() ? "" : ", ", toggle.name, saved->get<bool>() ? 1 : 0);
		}
	if (const auto cull = savedSettings.find("CullMode"); cull != savedSettings.end() && cull->is_number_unsigned() && SceneRenderer::SwitchValue(SceneRenderer::Switch::Cull).empty() &&
														  cull->get<std::uint32_t>() <= 2 && cull->get<std::uint8_t>() != requested.cullMode) {
		requested.cullMode = cull->get<std::uint8_t>();
		applied += fmt::format("{}cull {}", applied.empty() ? "" : ", ", requested.cullMode);
	}
	// The pipeline choice, unless CS_DCLF_PIPELINE set it.
	if (const auto saved = savedSettings.find("Pipeline"); saved != savedSettings.end() && saved->is_string() && SceneRenderer::SwitchValue(SceneRenderer::Switch::CpuPipeline).empty())
		if (const auto pipeline = SceneRenderer::PipelineOf(saved->get<std::string>()); pipeline && *pipeline != requested.pipeline) {
			requested.pipeline = *pipeline;
			applied += fmt::format("{}pipeline {}", applied.empty() ? "" : ", ", SceneRenderer::PipelineName(*pipeline));
		}
	if (const auto monitor = savedSettings.find("CompatibilityMonitor"); DCLF::Diagnostics::PlayerParity::kBuilt && monitor != savedSettings.end() && monitor->is_boolean() &&
																		 SceneRenderer::SwitchValue(SceneRenderer::Switch::PlayerParity).empty() && monitor->get<bool>() != DCLF::Diagnostics::PlayerParity::Requested()) {
		DCLF::Diagnostics::PlayerParity::Request(monitor->get<bool>());
		applied += fmt::format("{}compatibility monitor {}", applied.empty() ? "" : ", ", monitor->get<bool>() ? 1 : 0);
	}
	if (!applied.empty())
		logger::info("[DCLF] from the saved settings (where no switch is set): {}", applied);
	SceneRenderer::Toggles::Get().Commit(requested, "saved settings");
}

void DrawcallLimitFix::ClearShaderCache()
{
	// Every live render graph pipeline, whether DCLF is installed or not.
	RenderGraphRuntime::RequestShaderReload();
	// The engine-draw families' programs compile with CS's shader defines, which the clear may follow a change of (Effects 11 on or off).
	SceneRenderer::Family::RebuildAll();
}

void DrawcallLimitFix::NoteMaterialWritten(const RE::BSShaderMaterial* a_material)
{
	// Not installed, so nothing drains the captures. Each holds a reference, so the materials and textures would never be freed.
	if (!globals::features::drawcallLimitFix.installed)
		return;
	// CS's PBR materials reach Core through the material-write sink, like the features' write hooks.
	SceneRenderer::Api::NoteMaterialWritten(a_material);
}

namespace
{
	/** @brief SceneWriterFramework's Write. False when no plugin hosts it, in plain D3D11, and the caller stores. */
	bool SceneWrite(std::uint32_t a_kind, void* a_object, std::uint64_t a_value)
	{
		const auto* api = SceneRenderer::SceneWriter::Api();
		if (!api)
			return false;
		if (const auto result = api->Write(a_kind, a_object, a_value); result != SWF_OK)
			RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("SceneWriterFramework refused a scene write of kind {} (result {})", a_kind, result));
		return true;
	}
}

void DrawcallLimitFix::WriteHidden(RE::NiAVObject* a_object, bool a_hidden)
{
	if (a_object && !SceneWrite(SWF_WRITE_HIDDEN, a_object, a_hidden ? 1 : 0))
		a_object->SetAppCulled(a_hidden);
}

void DrawcallLimitFix::WriteShaderProperty(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property)
{
	if (a_geometry && !SceneWrite(SWF_WRITE_SHADER_PROPERTY, a_geometry, reinterpret_cast<std::uintptr_t>(a_property)))
		a_geometry->GetGeometryRuntimeData().shaderProperty = RE::NiPointer(a_property);
}

void DrawcallLimitFix::WriteAlphaFlags(RE::NiAlphaProperty* a_alpha, std::uint16_t a_flags)
{
	if (a_alpha && !SceneWrite(SWF_WRITE_ALPHA_FLAGS, a_alpha, a_flags))
		a_alpha->alphaFlags = a_flags;
}

void DrawcallLimitFix::PrecompileShader(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor)
{
	SceneRenderer::ShaderPrograms::Get().Precompile(a_shader, a_pixel, a_descriptor);
	// The engine draw families' ORG stages for the descriptor: the sky, the water, the screen blood and the shadow masks.
	SceneRenderer::Family::PrecompileStages(a_shader, a_pixel, a_descriptor);
}

void DrawcallLimitFix::PrecompileFamilyStages(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor)
{
	// The engine loaded a_shader. A program family's pipelines need it, and a warm cache may never hand it to a compile task.
	SceneRenderer::ShaderPrograms::NoteFamilyShader(a_shader);
	SceneRenderer::Family::PrecompileStages(a_shader, a_pixel, a_descriptor);
}

void DrawcallLimitFix::QueueProgramStages(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor)
{
	const auto type = a_shader.shaderType.get();
	if (type == RE::BSShader::Type::Lighting || type == RE::BSShader::Type::Utility)
		SceneRenderer::ShaderPrograms::Get().QueuePrecompile(a_shader, a_pixel, a_descriptor);
}

void DrawcallLimitFix::PrecompileDerivedStages(const RE::BSShader& a_utility)
{
	SceneRenderer::ShaderPrograms::Get().PrecompileDerivedStages(a_utility);
}

void DrawcallLimitFix::PostSetupResources()
{
	if (!installed)
		return;
	// After Deferred made its targets and the engine target set is declared: the pipelines are built for these formats from here on.
	SceneRenderer::DeclaredTargets::Init();
	// Their clients register before the setup's graph build, so they are in their anchors' graphs before the first world frame.
	SceneRenderer::Family::RunSetups();
}

void DrawcallLimitFix::OnMap(ID3D11Resource* a_resource, void* a_data)
{
	if (auto& mirror = SceneRenderer::ConstantMirror::Get(); mirror.Any())
		mirror.OnMap(a_resource, a_data);
}

void DrawcallLimitFix::OnUnmap(ID3D11Resource* a_resource)
{
	if (auto& mirror = SceneRenderer::ConstantMirror::Get(); mirror.Any())
		mirror.OnUnmap(a_resource);
}

void DrawcallLimitFix::MirrorFrameBuffer(ID3D11Buffer* a_buffer)
{
	if (globals::features::drawcallLimitFix.installed)
		SceneRenderer::ConstantMirror::Get().Watch(a_buffer);
}

void DrawcallLimitFix::OnUpdateSubresource(ID3D11Resource* a_resource, const D3D11_BOX* a_box, const void* a_data)
{
	if (auto& mirror = SceneRenderer::ConstantMirror::Get(); mirror.Any())
		mirror.OnUpdateSubresource(a_resource, a_box, a_data);
}

bool DrawcallLimitFix::SwitchedOn() { return SceneRenderer::SwitchOnUnlessZero(SceneRenderer::Switch::Dclf); }
bool DrawcallLimitFix::DrawsExteriorsOnGpu() const
{
	return loaded && SwitchedOn() && !SceneRenderer::Draws::CpuPipelineForCell(SceneRenderer::ActiveToggles(), false);
}

void DrawcallLimitFix::InstallPublishers()
{
	SceneRenderer::WriterPublish::InstallActors();
	SceneRenderer::WriterPublish::InstallObjects();
	SceneRenderer::ScenePublish::InstallScene();
}

void DrawcallLimitFix::InstallCaptureSections() { DCLF::CaptureSections::Install(); }

bool DrawcallLimitFix::PresentsHeld() { return SceneRenderer::LoadHold::PresentsHeld(); }

std::string DrawcallLimitFix::DescribeLoadHold() { return SceneRenderer::LoadHold::DescribeWaiting(); }

std::string DrawcallLimitFix::AuditFrameRows() { return DCLF::Diagnostics::AuditFrameRows(); }

void DrawcallLimitFix::UpdateWaterReflection(RE::TESWaterReflections* a_reflection) { DCLF::Features::Reflection::ReflectionFaces::UpdateReflection(a_reflection); }

std::uint32_t DrawcallLimitFix::SelectLightingTechnique(std::uint64_t a_flags) { return SceneRenderer::SelectLightingTechnique(a_flags); }
