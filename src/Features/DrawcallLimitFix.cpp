// The feature shell. Lifecycle points forward to SceneRenderer/Render/FrameDriver, whose game half runs on the game thread and whose render
// half runs on the render thread.
#include "DrawcallLimitFix.h"
#include "DrawcallLimitFix/Diagnostics/Capture/CaptureSections.h"
#include "Snapshot/PrecipitationOcclusion.h"
#include "Snapshot/Publication.h"

#include "DrawcallLimitFix/Diagnostics/Install.h"
#include "DrawcallLimitFix/Diagnostics/PlayerParity.h"
#include "DrawcallLimitFix/Diagnostics/Reports/FrameSummary.h"
#include "EnginePorts/ForeignHooks/ForeignHooks.h"
#include "Features/DrawcallLimitFix/Features/FeatureList.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LocalShadowLights.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "Features/DrawcallLimitFix/Native/RenderDepth.h"
#include "Features/DrawcallLimitFix/Schedule/Schedule.h"
#include "Features/Skylighting.h"
#include "Features/UnifiedWater/WorldFlowMap.h"
#include "HangWatchdog.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/CaptureControls.h"
#include "RemoteControl/GpuCounters.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderScene.h"
#include "RenderGraph/Native/SceneClient.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "SceneRenderer/Gpu/Pipelines/DeclaredTargets.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/FoliageVisibility.h"
#include "SceneRenderer/Gpu/SceneTable.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/FrameTicket.h"
#include "SceneRenderer/Runtime/SceneGraph.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "ShaderCache.h"
#include "ShaderTools/StartupStages.h"
#include "Utils/Clocks.h"
#include "Utils/DebugSection.h"
#include "Utils/FileSystem.h"
#include "Utils/Switches.h"
#include "Utils/VersionedRelocation.h"

#include "RenderGraph/MemoryWindow.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Render/Snapshot/ViewBatches.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "State.h"

#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"

#include <ORGModuleServices/BackingPool.h>

#include <numeric>

namespace
{
	// Ends the game when the scene pump has stopped, rather than keeping the last snapshot forever.
	void WatchScenePump()
	{
		// A pass for a game frame's inputs ends a frame or two after they are posted. The lag is measured from the newest posted step, not the
		// render's: a repeated render (while the game is paused or unfocused) takes a scene step of its own but posts nothing, so it owes no pass.
		// The bound leaves room for a slow pass at a load, and the clock leaves out the time the PC slept.
		constexpr std::uint64_t kLagMs = 30'000;
		static bool lagging = false;
		static std::uint32_t lagDone = 0;   // the last scene pass's frame when lagSince was taken
		static std::uint64_t lagSince = 0;  // Util::AwakeMs
		const auto frame = SceneRenderer::Scene::FrameView::Get().PostedStep();
		const auto done = SceneRenderer::IndirectDraws::Get().ScenePassDoneFrame();
		if (frame <= done) {
			lagging = false;
			return;
		}
		const auto now = Util::AwakeMs();
		if (!std::exchange(lagging, true) || std::exchange(lagDone, done) != done)
			lagSince = now;
		if (now - lagSince <= kLagMs)
			return;
		const auto reason = fmt::format("no scene pass has ended for {:.0f} s (the last for frame {}, inputs posted for frame {})", static_cast<double>(now - lagSince) / 1000.0, done, frame);
		// The hang report shows whether a pass is stuck, the lane lost its wake or no worker ran it.
		logger::error("[DCLF] {}", reason);
		const auto pump = SceneRenderer::Scene::Coordinator::Get().DescribeScenePump();
		logger::error("[DCLF] {}", pump.text);
		HangWatchdog::WriteReport(fmt::format("DCLF: {}", reason), pump.passThread);
		RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{}. The world is drawn through DCLF alone, so it cannot switch off", reason));
	}

	void BeginSceneFrame()
	{
		WatchScenePump();
		SceneRenderer::FrameDriver::Get().SceneFrameStart();
	}

	void BeginRenderHalf()
	{
		WatchScenePump();
		SceneRenderer::FrameDriver::Get().SceneRenderStart();
	}

	// The Z-prepass, with the views' depth work, inside the depth pass. The world camera is still current, and the kPOST_ZPREPASS_COPY at the
	// end of the pass will include DCLF's objects.
	void DepthPassDrawn()
	{
		SceneRenderer::FrameDriver::Get().DepthCommitted();
	}

	// The render graph's frame and CS's frame call DCLF through these, set before any frame runs.
	[[maybe_unused]] const bool clientHooksSet = [] {
		using SceneRenderer::FrameDriver;
		using SceneRenderer::FrameTicket;
		// While a load hold keeps the world off screen, or play's pipeline builds are queued.
		RenderGraph::Frame::Driver::wantsWideBackground = [] {
			const auto& dclf = globals::features::drawcallLimitFix;
			return dclf.Installed() && (SceneRenderer::LoadHold::PresentsHeld() || SceneRenderer::GetForegroundBuildProgress().active);
		};
		RenderGraph::Engine::Native::sceneClient = {
			.gameHalfStart = [] { FrameDriver::Get().GameHalfStart(); },
			.gameTicket = []() -> std::shared_ptr<const void> { return FrameDriver::Get().GameTicket(); },
			.gameHalfEnd = [] { FrameDriver::Get().GameHalfEnd(); },
			.capturePlainLights = [](const Snapshot::FrameSnapshot& a_snapshot) -> std::shared_ptr<const void> {
				return DCLF::LocalShadowLights::CapturePlainLights(&a_snapshot);
			},
			.adoptPlainLights = [](std::shared_ptr<const void> a_lights) { DCLF::LocalShadowLights::AdoptPlainLights(std::static_pointer_cast<const DCLF::PlainLights>(std::move(a_lights))); },
			.beginRenderHalf = &BeginRenderHalf,
			.depthPassDrawn = &DepthPassDrawn,
			.ticketSuperseded = [](const std::shared_ptr<const void>& a_old, const std::shared_ptr<const void>& a_fresh) {
				if (a_old)
					FrameDriver::Get().TicketSuperseded(*static_cast<const FrameTicket*>(a_old.get()), static_cast<const FrameTicket*>(a_fresh.get())); },
			.expectTicket = [](std::shared_ptr<const void> a_ticket) { FrameDriver::Get().ExpectTicket(std::static_pointer_cast<const FrameTicket>(std::move(a_ticket))); },
			.epochsRun = [] { return SceneRenderer::EpochsRun(); },
			.drawsShadowViews = [] { return SceneRenderer::IndirectDraws::Get().DrawsShadowViews(); },
		};
		return true;
	}();
}

void DrawcallLimitFix::PostLoad()
{
	// SceneWriterFramework's election. Without CS's, the engine's stores stay unpatched unless another plugin's SWF elects.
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
	if (auto* ui = RE::UI::GetSingleton()) {
		static MainMenuSink sink;
		ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&sink);
	}
	SceneRenderer::SceneWriter::CheckIntegrity();
	RenderGraph::Engine::ForeignHooks::SetKnownStub([](std::uintptr_t a_target) {
		const auto* provider = SceneRenderer::SceneWriter::Api();
		return provider && provider->ResolveSite(a_target, nullptr, nullptr, nullptr) == SWF_OK;
	});
	SceneRenderer::DeclaredTargets::InitShadows();
	if (installed) {
		SceneRenderer::Scene::InstallHairVisibility();
		WaterFlowMap::Load();
	}
}

void DrawcallLimitFix::GameReset()
{
	SceneRenderer::LoadedCapture::Clear();
	// The old scene goes before the new world's cells come.
	SceneRenderer::FrameDriver::Get().LeaveWorld();
}

void DrawcallLimitFix::PreparePipelineStages()
{
	if (installed && RenderGraphRuntime::Get().IsActive())
		SceneRenderer::DrawPipelines::Get().PrepareStages();
}

void DrawcallLimitFix::StartPipelinePrecompile()
{
	if (!RenderGraphRuntime::Get().IsActive())
		return;
	// The shadow keys need the shadow map format and the Utility shader, which exist once the data has loaded.
	SceneRenderer::DeclaredTargets::InitShadows();
	SceneRenderer::DrawPipelines::Get().StartPrecompile();
}

SceneRenderer::Api::PrecompileProgress DrawcallLimitFix::GetPipelinePrecompileProgress() { return SceneRenderer::DrawPipelines::Get().GetPrecompileProgress(); }

org::async::ForegroundBuildProgress DrawcallLimitFix::GetPlayPipelineProgress() { return SceneRenderer::GetForegroundBuildProgress(); }

SceneRenderer::Api::RaySceneAccess DrawcallLimitFix::GetRayScene()
{
	return DCLF::Features::RayScene::Access();
}

DrawcallLimitFix::DrawCounts DrawcallLimitFix::GetDrawCounts()
{
	using SceneRenderer::Direct::ViewType;
	const auto& drawn = SceneRenderer::Direct::LastDrawn();
	const auto of = [&](ViewType a_view) { return drawn[static_cast<std::size_t>(a_view)]; };
	DrawCounts counts{ .main = of(ViewType::Main), .decals = of(ViewType::Decal), .forward = of(ViewType::Forward), .refraction = of(ViewType::Refraction), .water = of(ViewType::Water) };
	if (SceneRenderer::Draws::CpuPipelineForCell(SceneRenderer::PipelineSetting().Adopted(), RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::Interior()))) {
		counts.sunShadows = of(ViewType::Sun);
		counts.localShadows = of(ViewType::Spot) + of(ViewType::Point);
		const auto sets = std::span(drawn).subspan(static_cast<std::size_t>(ViewType::ViewSetFirst), SceneRenderer::Api::kMaxViewSets);
		counts.otherViews = std::accumulate(sets.begin(), sets.end(), of(ViewType::SkyOccluder) + of(ViewType::PrecipOccluder));
	} else {
		const auto& stats = SceneRenderer::IndirectDraws::Get().GetStats();
		counts.main = stats.counts[SceneRenderer::Draws::kCountDrawnWord];
		counts.decals = stats.decalsDrawn;
	}
	return counts;
}

bool DrawcallLimitFix::LoadHeld() const
{
	return installed && SceneRenderer::LoadHold::Active();
}

namespace
{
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
	// Checked before any hook is written. Optional sites warn and skip at their own install.
	if (const auto missing = SceneRenderer::SceneWriter::MissingReason(); !missing.empty())
		RenderGraph::Engine::Native::RequireDclf(missing);
	Hooks::Preflight();
	SceneRenderer::Extensions::PreflightFeatures(DCLF::Features::List());
	if (const auto conflicts = SceneRenderer::HookSites::Conflicts(); !conflicts.empty())
		RenderGraph::Engine::Native::RequireDclf(fmt::format("its hooks conflict with another plugin's ({})", conflicts));
	logger::info("[DCLF] hook preflight: {} sites checked, no conflicts", SceneRenderer::HookSites::Checked());
	// Declaring the engine's targets asks for the device's support, so this goes first.
	SceneRenderer::FoliageVisibility::Plan();
	SceneRenderer::SceneTracker::Get().Install();
	SceneRenderer::Scene::InstallSceneEvents();
	SceneRenderer::LoadHold::Install();
	// These must go in before DCLF's own engine side reads what they change, and before DCLF's threads start.
	SceneRenderer::Extensions::InstallEarlyHooks(DCLF::Features::List());
	DCLF::Diagnostics::Install();
	SceneRenderer::MaterialWrites::Install();
	SceneRenderer::Extensions::InstallUpdateEntry();
	// Registered before DCLF's threads start and read-only after.
	SceneRenderer::Extensions::InstallFeatures(DCLF::Features::List(), DCLF::Integrations::List(), DCLF::Schedule::Frame());
	// Before the render graph initializes, which turns the scene's segments into lane-only build epochs.
	SceneRenderer::RegisterSceneSource();
	// Starts DCLF's threads and state graph.
	(void)SceneRenderer::Runtime::SceneGraph::Shared();
	Hooks::Install();
	installed = true;
	// The pump's passes only apply events until the first frame runs DCLF.
	SceneRenderer::Scene::Coordinator::Get().SetScenePassMode(false);
	SceneRenderer::Scene::Coordinator::Get().StartScenePump();
	// Logged always, since a silent log looks the same as a switch that never reached the game.
	logger::info("[DCLF] switches: {}", SceneRenderer::SwitchSummary());
	if (const auto reduced = SceneRenderer::ReducedFeatures(); reduced.empty())
		logger::info("[DCLF] featureset: full (every feature on)");
	else
		logger::warn("[DCLF] featureset: REDUCED by {}; this run does not exercise DCLF's full featureset", reduced);
	// A hook can pass the preflight and still fail to attach.
	if (const auto failed = SceneRenderer::HookSites::Conflicts(); !failed.empty())
		RenderGraph::Engine::Native::RequireDclf(fmt::format("its hooks did not all install ({})", failed));
}

void DrawcallLimitFix::SetupResources()
{
	auto& graph = RenderGraphRuntime::Get();
	// The graph has a shader compiler from here on.
	if (graph.IsActive())
		StartupStages::Open();
	// The hooks went in before any device existed, so its support is checked here.
	if (!graph.Host())
		RenderGraph::Engine::Native::RequireDclf("the render graph has no host");
	if (!SceneRenderer::DrawPipelines::Get().Enabled())
		RenderGraph::Engine::Native::RequireDclf(
			"the GPU or driver lacks the indirect pipelines DCLF draws with (see the [DCLF] Indirect pipelines line)");
	// CS's setup join builds these before the first frame.
	SceneRenderer::SetupPrograms::Queue();
}

void DrawcallLimitFix::Reset()
{
	// At every Present, menus included: the coordinator's queues hold references to attached subtrees and must not grow while no world is drawn.
	SceneRenderer::FrameDriver::Get().EndFrame();
}

Feature::BootToggleLock DrawcallLimitFix::GetBootToggleLock() const
{
	return { T("feature.dclf.graph_mode_locked", "Locked by the render graph"),
		T("feature.dclf.graph_mode_locked_tooltip",
			"The render graph draws the world through Drawcall Limit Fix, so it cannot be turned off.") };
}

void DrawcallLimitFix::Hooks::Main_Update_Entry::thunk(void* a_stages)
{
	func(a_stages);
	SceneRenderer::Extensions::AtUpdateEntry();
	SceneRenderer::Scene::FrameView::Get().DropLeftWorldDeltas();
}

std::int64_t DrawcallLimitFix::Hooks::Main_Draw_Early::thunk(void*)
{
	// The capture ran Main::SetupSunAndSky's game half and queued water work (Native/WaterEffects.h), which is drawn here because nothing
	// draws between this point and Main::Draw's RenderWaterEffects call. In a routed update's game half (Native::Scene::PrepareFrame) only
	// DCLF's ticket is made, and the rest runs at the render's start (Native::Scene::RecordFrame).
	namespace Water = RenderGraph::Engine::Native::WaterEffects;
	if (RenderGraph::Engine::Native::Scene::InGameHalf()) {
		SceneRenderer::FrameDriver::Get().SceneGameStart();
	} else {
		BeginSceneFrame();
		Water::Render();
	}
	return static_cast<std::int64_t>(Water::SunAndSkyResult());
}

void DrawcallLimitFix::BeforeShadowMaps()
{
	// Before anything asks whether the shadow views are drawn.
	DCLF::Features::Shadows::Native::AdoptShadowViews();
	SceneRenderer::FrameDriver::Get().BeforeShadowMaps();
}

void DrawcallLimitFix::AfterShadowMaps()
{
	SceneRenderer::FrameDriver::Get().AfterShadowMaps();
	DCLF::Features::Shadows::Native::KeepSubmittedMaps();
}

void DrawcallLimitFix::EarlyPrepass()
{
	SceneRenderer::FrameDriver::Get().EarlyPrepass();
}

bool DrawcallLimitFix::OcclusionReady(OcclusionMap a_map)
{
	static_assert(kSkyOcclusion == static_cast<std::uint32_t>(SceneRenderer::Api::OcclusionMap::Sky) &&
				  kPrecipitationOcclusion == static_cast<std::uint32_t>(SceneRenderer::Api::OcclusionMap::Precipitation));
	return SceneRenderer::FrameDriver::Get().OcclusionReady(a_map);
}

bool DrawcallLimitFix::OcclusionDrawn(OcclusionMap a_map)
{
	return SceneRenderer::FrameDriver::Get().OcclusionDrawn(a_map);
}

void DrawcallLimitFix::OcclusionView(OcclusionMap a_map)
{
	const auto& map = SceneRenderer::Extensions::OcclusionMapOf(a_map);
	if (!map.camera)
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
	// Skylighting sets up the maps itself.
	if (globals::features::skylighting.loaded)
		return;
	// The capture has placed the mask's camera and set the rain emitter's projection.
	if (EngineMask() && OcclusionReady(kPrecipitationOcclusion))
		OcclusionView(kPrecipitationOcclusion);
}

void DrawcallLimitFix::Hooks::Main_Precipitation_RenderOcclusion::thunk()
{
	// The shadow epoch drew the mask.
}

void DrawcallLimitFix::Prepass()
{
	SceneRenderer::FrameDriver::Get().Prepass();
}

void DrawcallLimitFix::Hooks::Main_RenderDepth::thunk(bool a_firstPerson, bool a_a2)
{
	RenderGraph::Engine::Native::RenderDepth(a_firstPerson, a_a2);
}

namespace
{
	std::uintptr_t DepthPassSite() { return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x395, 0x395, 0x3B3); }
	std::uintptr_t ScenePhaseSite() { return REL::RelocationID(35560, 36559).address() + 0xD3; }
	std::uintptr_t PrecipitationMaskSite() { return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x3A1, 0x3A1, 0x3BF); }
}

void DrawcallLimitFix::Hooks::Preflight()
{
	// DCLF's thunks never call on, so a hook another plugin put at one of these calls is skipped with it.
	SceneRenderer::HookSites::RequireSkippingCall("Main::Draw's depth pass call", DepthPassSite(), "while CS draws the game");
	SceneRenderer::HookSites::RequireSkippingCall("Main::Draw's first call", ScenePhaseSite(), "while CS draws the game");
	// Skylighting takes the mask's call itself.
	if (!globals::features::skylighting.loaded)
		SceneRenderer::HookSites::RequireSkippingCall("Main::Draw's precipitation mask call", PrecipitationMaskSite(), "while CS draws the game");
}

void DrawcallLimitFix::Hooks::Install()
{
	stl::write_thunk_call<Main_RenderDepth>(DepthPassSite());
	stl::write_thunk_call<Main_Draw_Early>(ScenePhaseSite());
	logger::info("[DCLF] scene phase hook installed on Main::Draw");
	// A detour on the function, so that a plugin's hook on the call itself (ShadowBoost's, or .NET Script Framework's frame event, which
	// rewrites the call into a jump) stays outside it.
	// Without this hook nothing takes the decoder's write lists, which stalls the retirement chain and keeps every released engine reference.
	stl::detour_thunk<Main_Update_Entry>(REL::Offset(SceneRenderer::Engine::Address::kStagesReset).address());
	if (!Main_Update_Entry::func.address())
		RenderGraph::Fatal("Drawcall Limit Fix", "Main::Update's first call's function could not be detoured");
	if (!globals::features::skylighting.loaded) {
		stl::write_thunk_call<Main_Precipitation_RenderOcclusion>(PrecipitationMaskSite());
		logger::info("[DCLF] precipitation mask hook installed on Main::Draw (without Skylighting)");
	}
	// The game update is over at its capture, so a detach still waiting for a re-attach is a removal.
	Snapshot::RegisterCapture([](Snapshot::Builder& a_builder) {
		SceneRenderer::SceneTracker::Get().PushHeldDetaches();
		SceneRenderer::FrameDriver::Get().NoteUpdate(a_builder.Built().events);
	});
	// The water port's game values, after the water update the capture ran.
	Snapshot::RegisterCapture(&DCLF::Features::Water::Port::CaptureGame);
}

void DrawcallLimitFix::BeforeOpaquePass()
{
	SceneRenderer::FrameDriver::Get().BeforeOpaquePass();
}

void DrawcallLimitFix::AfterOpaquePass()
{
	SceneRenderer::FrameDriver::Get().AfterOpaquePass();
}

void DrawcallLimitFix::DrawMembranes()
{
	DCLF::Features::MenuViews::DrawWorldMembranes();
}

#define I18N_KEY_PREFIX "feature.dclf."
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
				->Format(TKEY("violation_logs"), { { "folder", folder ? Util::PathHelpers::ToUtf8(*folder) : std::string() } },
					"Please send your logs to the Community Shaders developers: CommunityShaders.log, which also holds the DCLF log, from the SKSE "
					"log folder ({folder}). This warning stays until you exit the game.")
				.c_str());
		ImGui::PopTextWrapPos();
		ImGui::Separator();
	}

	/** @brief Other plugins' hooks on engine code the native renderer never runs, by plugin. Nothing when there is none. */
	void DrawPluginHooks()
	{
		namespace NeverRun = RenderGraph::Engine::NeverRun;
		const auto* report = RenderGraph::Engine::ForeignHooks::Latest();
		if (!report || report->plugins.empty())
			return;
		Util::Text::WrappedWarning("%s", T(TKEY("plugin_hooks.title"),
											 "Some mods change parts of the game's own renderer. Community Shaders draws the game with its native renderer, which doesn't use that code. "
											 "These changes do nothing, so a part of these mods may be missing in the game."));
		for (const auto& plugin : report->plugins) {
			std::string areas;
			for (const auto area : plugin.areas)
				areas += fmt::format("{}{}", areas.empty() ? "" : "; ", NeverRun::AreaText(area, &T));
			ImGui::Bullet();
			ImGui::TextWrapped("%s", I18n::GetSingleton()->Format(TKEY("plugin_hooks.plugin"), { { "plugin", plugin.module }, { "areas", areas } }, "{plugin} changes: {areas}").c_str());
		}
		if (ImGui::TreeNodeEx(T(TKEY("plugin_hooks.details"), "Details for mod authors"))) {
			for (const auto& plugin : report->plugins)
				for (const auto& hook : plugin.hooks) {
					ImGui::TextWrapped("%s: %s (%s)", plugin.module.c_str(), hook.function.c_str(), hook.where.c_str());
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted(I18n::GetSingleton()->Format(TKEY("plugin_hooks.target"), { { "target", hook.target } }, "The hook leads to {target}.").c_str());
						ImGui::TextUnformatted(hook.callers.empty() ? T(TKEY("plugin_hooks.replaced"), "The native renderer does this function's work itself.") :
																	  I18n::GetSingleton()->Format(TKEY("plugin_hooks.callers"), { { "callers", hook.callers } }, "Only these call it, and the native renderer runs none of them: {callers}.").c_str());
					}
				}
			ImGui::TreePop();
		}
		ImGui::Separator();
	}
}
#undef I18N_KEY_PREFIX

void DrawcallLimitFix::DrawSettings()
{
	DrawViolationWarning();
	DrawPluginHooks();
	// First, because a problem report needs it.
	CaptureControls::DrawLink();
	DCLF::Diagnostics::PlayerParity::DrawPanel();
	DrawSceneWriterPanel();
	if (ImGui::TreeNodeEx(T("feature.dclf.draws.title", "How DCLF draws"), ImGuiTreeNodeFlags_DefaultOpen)) {
		auto& setting = SceneRenderer::PipelineSetting();
		int pipeline = static_cast<int>(setting.Get());
		const char* const pipelines[] = { T("feature.dclf.draws.pipeline_auto", "Auto"), T("feature.dclf.draws.pipeline_gpu", "GPU-driven"),
			T("feature.dclf.draws.pipeline_cpu", "CPU-driven") };
		if (ImGui::Combo(T("feature.dclf.draws.pipeline", "Pipeline"), &pipeline, pipelines, static_cast<int>(std::size(pipelines))))
			setting = static_cast<SceneRenderer::Pipeline>(pipeline);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.dclf.draws.pipeline_tooltip",
				"GPU-driven: the draws culled and recorded on the GPU. CPU-driven: culled on DCLF's worker threads and drawn with direct draws "
				"recorded into the frame's command lists. Auto draws exteriors GPU-driven and interiors CPU-driven. A change "
				"takes effect once its passes are built in the background."));
		ImGui::Text(SceneRenderer::Draws::CpuFrame() ? T("feature.dclf.draws.now_cpu", "Now: CPU-driven (%s)") : T("feature.dclf.draws.now_gpu", "Now: GPU-driven (%s)"),
			SceneRenderer::Draws::AttachedGraphConditions().interior ? T("feature.dclf.draws.interior", "interior") : T("feature.dclf.draws.exterior", "exterior"));
		if (SceneRenderer::Draws::GpuPipelineSupported() == SceneRenderer::Draws::GpuPipelineSupport::None)
			ImGui::TextWrapped("%s", T("feature.dclf.draws.cpu_forced", "This GPU or driver has no counted indirect draws: every cell draws CPU-driven."));
		ImGui::TreePop();
	}
	if (!ImGui::TreeNodeEx(T("feature.dclf.advanced", "Advanced")))
		return;
	if (Util::Button(T("feature.dclf.tools.reload_shaders", "Reload shaders")))
		RenderGraphRuntime::RequestShaderReload();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.dclf.tools.reload_shaders_tooltip",
			"Builds every live render graph pipeline (DCLF's graphics pipelines, every compute program) again from Data/Shaders as it is now. The "
			"current pipelines draw until every graph is built again with the new ones; one that fails to compile keeps its previous "
			"pipeline (the log names the error)."));
	ImGui::SameLine();
	if (Util::Button(T("feature.dclf.tools.vram", "VRAM attribution")))
		RenderGraphMemory::OpenWindow();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.dclf.tools.vram_tooltip",
			"Opens VRAM attribution: every render graph resource (DCLF's tables, pools and targets among them) "
			"with its owner and the size of its allocation, reconciled against the driver's heap usage."));
	ImGui::TreePop();
}

void DrawcallLimitFix::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	ImGui::SeparatorText(T("feature.dclf.this_frame", "This frame"));
	// The first line, how DCLF draws now, is long.
	const auto lines = DCLF::Reports::FrameSummary();
	for (std::size_t i = 0; i < lines.size(); ++i) {
		if (i == 0)
			ImGui::TextWrapped("%s", lines[i].c_str());
		else
			ImGui::TextUnformatted(lines[i].c_str());
	}
}

namespace
{
	/** @brief The player's choices. A set switch wins over them for its run and is not saved. */
	struct SavedSettings
	{
		std::string Pipeline{ SceneRenderer::PipelineName(SceneRenderer::Pipeline::Auto) };
		bool CompatibilityMonitor = false;
	};
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(SavedSettings, Pipeline, CompatibilityMonitor)

	SavedSettings chosenSettings;
}

void DrawcallLimitFix::SaveSettings(json& o_json)
{
	namespace PlayerParity = DCLF::Diagnostics::PlayerParity;
	if (const auto pipeline = SceneRenderer::PipelineSetting().Get(); ::Switches::Value("CS_DCLF_PIPELINE").empty() || pipeline != SceneRenderer::SeededPipeline())
		chosenSettings.Pipeline = SceneRenderer::PipelineName(pipeline);
	if (const bool on = PlayerParity::Requested(); ::Switches::Value("CS_DCLF_PLAYER_PARITY").empty() || on != ::Switches::On("CS_DCLF_PLAYER_PARITY"))
		chosenSettings.CompatibilityMonitor = on;
	o_json = chosenSettings;
}

void DrawcallLimitFix::LoadSettings(json& o_json)
{
	chosenSettings = o_json;
	SceneRenderer::PipelineSetting() = ::Switches::Value("CS_DCLF_PIPELINE").empty() ? SceneRenderer::PipelineOf(chosenSettings.Pipeline).value_or(SceneRenderer::Pipeline::Auto) :
	                                                                                   SceneRenderer::SeededPipeline();
	DCLF::Diagnostics::PlayerParity::Request(::Switches::Value("CS_DCLF_PLAYER_PARITY").empty() ? chosenSettings.CompatibilityMonitor : ::Switches::On("CS_DCLF_PLAYER_PARITY"));
}

void DrawcallLimitFix::RestoreDefaultSettings()
{
	json defaults = json::object();
	LoadSettings(defaults);
}

void DrawcallLimitFix::ClearShaderCache()
{
	// These programs compile with CS's shader defines, which may have changed (Effects 11 on or off).
	SceneRenderer::Family::RebuildAll();
}

void DrawcallLimitFix::NoteMaterialWritten(const RE::BSShaderMaterial* a_material)
{
	SceneRenderer::Api::NoteMaterialWritten(a_material);
}

namespace
{
	/** @brief False when no plugin hosts SceneWriterFramework, and the caller must store. */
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

void DrawcallLimitFix::QueueStartupStages(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor)
{
	SceneRenderer::ShaderPrograms::Get().QueueStartupStages(a_shader, a_pixel, a_descriptor);
	// The sky's, the water's, the screen blood's and the shadow masks' stages.
	SceneRenderer::Family::QueueStartupStages(a_shader, a_pixel, a_descriptor);
}

void DrawcallLimitFix::NoteShaderLoaded(const RE::BSShader& a_shader)
{
	SceneRenderer::ShaderPrograms::NoteFamilyShader(a_shader);
	if (a_shader.shaderType.get() == RE::BSShader::Type::Utility)
		SceneRenderer::ShaderPrograms::Get().QueueDerivedStages(a_shader);
}

void DrawcallLimitFix::PostSetupResources()
{
	// Deferred has made its targets and the engine target set is declared, so the formats are final.
	SceneRenderer::DeclaredTargets::Init();
	// Their clients register before the setup's graph build, so they are in their anchors' graphs before the first world frame.
	SceneRenderer::Family::RunSetups();
}

bool DrawcallLimitFix::DrawsExteriorsOnGpu() const
{
	return !SceneRenderer::Draws::CpuPipelineForCell(SceneRenderer::PipelineSetting().Adopted(), false);
}

bool DrawcallLimitFix::DrawsExteriorsOnGpuIn(const RenderGraph::Frame::Inputs& a_in) const
{
	return !SceneRenderer::Draws::CpuPipelineForCell(a_in.Get(SceneRenderer::PipelineSetting()), false);
}

RenderGraph::Frame::Dependency DrawcallLimitFix::PipelineDependency() { return RenderGraph::Frame::DependencyOf(SceneRenderer::PipelineSetting()); }

void DrawcallLimitFix::InstallPublishers()
{
	SceneRenderer::WriterPublish::InstallActors();
	SceneRenderer::WriterPublish::InstallObjects();
	SceneRenderer::ScenePublish::InstallScene();
}

void DrawcallLimitFix::InstallCaptureSections() { DCLF::CaptureSections::Install(); }

bool DrawcallLimitFix::PresentsHeld() { return SceneRenderer::LoadHold::PresentsHeld(); }

std::uint32_t DrawcallLimitFix::SelectLightingTechnique(std::uint64_t a_flags) { return SceneRenderer::SelectLightingTechnique(a_flags); }
