// Ports of Main::CalculateAndDrawShadowCasterLights (AE 107132, SE 100414 with its sun part SE 100418), CalculateActiveShadowCasterLights
// (AE 107137, SE 100419; its loop is LightSelection's) and Main::RenderShadowMaps (AE 107133, SE 100415), less the culls and
// registrations DCLF replaces. The game-visible effects of the main culls are in Snapshot/SideEffects.h.

#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"

#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Engine/ShadowEngineAddresses.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Local/LightViews.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/EngineCameras.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LocalCameras.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunCamera.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/ChainedCalls.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Snapshot/EngineReads.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace DCLF::Features::Shadows::Native
{
	namespace
	{
		std::uint32_t keptThisFrame = 0;                  // game side, inside SelectCasters
		std::vector<RE::BSShadowLight*> keptLocals;       // game side: the local lights KeepLocal kept this selection
		std::vector<const RE::BSShadowLight*> drawnMaps;  // render side: the lights RenderShadowMaps drew this frame

		using ::RenderGraph::Engine::Native::Access::Global;

		std::uint32_t& LightCount() { return SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kShadowLightCount); }
		std::uint32_t& MaskCounter() { return Global<std::uint32_t>(REL::RelocationID(528092, 415037)); }  // the next mask index
		std::uint32_t& InsideMask() { return SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kShadowInsideMask); }
		std::uint8_t& FocusFound() { return Global<std::uint8_t>(REL::RelocationID(528096, 415041)); }
		std::uint32_t& KeptLights() { return Global<std::uint32_t>(REL::RelocationID(528090, 415035)); }  // gLastFrameEnabledShadowCasterLightCount
		RE::BSShadowLight*& LastFocusHost() { return Global<RE::BSShadowLight*>(REL::RelocationID(528315, 415267)); }
		std::uint8_t& LensFlaresOn() { return Global<std::uint8_t>(REL::RelocationID(513349, 391128)); }
		RE::ShadowSceneNode* SceneNode() { return SceneRenderer::Engine::Global<RE::ShadowSceneNode*>(SceneRenderer::Engine::Address::kShadowSceneNode); }

		/** @brief AE 106367: every shadowLightsAccum slot emptied, its light's mask index reset. */
		void ResetAccumulated(RE::ShadowSceneNode& a_node)
		{
			auto& accumulated = a_node.GetRuntimeData().shadowLightsAccum;
			for (auto& light : accumulated) {
				if (light) {
					light->GetRuntimeData().maskIndex = 0xFF;
					light = nullptr;
				}
			}
		}

		/** @brief AE 106365: a_light into a_slots slots from a_first. A light it displaces loses its mask index. */
		void Keep(RE::ShadowSceneNode& a_node, RE::BSShadowLight* a_light, std::uint32_t a_first, std::uint32_t a_slots)
		{
			auto& accumulated = a_node.GetRuntimeData().shadowLightsAccum;
			for (std::uint32_t slot = a_first; slot < a_first + a_slots && slot < accumulated.size(); ++slot) {
				if (auto* old = accumulated[slot]; old && old != a_light)
					old->GetRuntimeData().maskIndex = 0xFF;
				accumulated[slot] = a_light;
			}
		}

		RE::NiCamera* WorldCamera()
		{
			const auto* graph = SceneRenderer::Engine::Global<const std::byte*>(SceneRenderer::Engine::Address::kWorldSceneGraph);
			return graph ? SceneRenderer::Engine::At<RE::NiCamera*>(graph, 0x128) : nullptr;
		}

		/** @brief The sun's part of 107132 and of CalculateActive. */
		void SelectSun(RE::ShadowSceneNode& a_node, RE::NiCamera& a_world, bool a_focusOn)
		{
			auto* sun = a_node.GetRuntimeData().sunShadowDirLight;
			if (!sun)
				return;
			if (SceneRenderer::Engine::Global<std::uint8_t>(SceneRenderer::Engine::Address::kSunOff)) {
				ReturnShadowmaps(*sun);
				return;
			}
			auto& data = sun->GetRuntimeData();
			data.drawFocusShadows = a_focusOn;
			auto& board = Sun::SunBoard();
			UpdateSunCamera(*sun, a_world, board);
			// A hidden light keeps its last fit, as in the engine.
			board.valid = board.count != 0;
			board.sceneFrame = Scene::FrameView::Get().SceneStep();
			if (a_focusOn) {
				UpdateFocusCameras(*sun, a_world);
				FocusFound() = 1;
			}
			Keep(a_node, sun, LightCount(), sun->shadowMapCount);
			++keptThisFrame;
			data.maskIndex = MaskCounter()++;
			InsideMask() |= 1u << (LightCount() & 31);
			AccumulateBookkeeping(*sun, LightCount());
			if (a_focusOn) {
				PrepareFocusAccumulators(*sun);
				LastFocusHost() = nullptr;
			}
		}

		/**
		 * @brief 107132's call after the full-frustum cull (AE 106323, which sets culling globals the frame reads), through the call site, so
		 * another plugin's hook on it still runs.
		 */
		void AfterFullFrustum()
		{
			// Read at the first use, once every plugin has placed its hooks.
			static const auto target = [] {
				const auto called = Util::VersionedRelocation::GetCallTarget(RenderGraph::Engine::Native::ChainedCalls::AfterFullFrustumSite());
				if (!called)
					::RenderGraph::Fatal("Drawcall Limit Fix", "CalculateAndDrawShadowCasterLights has no call where the shadow selection calls through");
				return reinterpret_cast<void (*)(RE::ShadowSceneNode*, void*)>(called);
			}();
			target(SceneNode(), SceneRenderer::Engine::Global<void**>(SceneRenderer::Engine::Address::kListProcesses)[0]);
		}
	}

	bool UpdateLightCamera(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera, bool* a_inView)
	{
		if (a_light.GetIsParabolicLight())
			return UpdateParabolicCamera(static_cast<RE::BSShadowParabolicLight&>(a_light), a_worldCamera, a_inView);
		if (a_light.GetIsFrustumLight())
			return UpdateFrustumCamera(static_cast<RE::BSShadowFrustumLight&>(a_light), a_worldCamera, a_inView);
		return false;
	}

	void FocusHost(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera)
	{
		UpdateFocusCameras(a_light, a_worldCamera);
		PrepareFocusAccumulators(a_light);
		a_light.GetRuntimeData().drawFocusShadows = true;
		FocusFound() = 1;
		LastFocusHost() = &a_light;
	}

	void KeepLocal(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera)
	{
		auto* node = SceneNode();
		const std::uint32_t first = LightCount();
		Keep(*node, &a_light, first, 1);
		++keptThisFrame;
		keptLocals.push_back(&a_light);
		a_light.GetRuntimeData().maskIndex = MaskCounter()++;
		ProjectLightRect(a_light, a_worldCamera, first);
		AccumulateBookkeeping(a_light, LightCount());
	}

	void PlaceKeptLights(RE::ShadowSceneNode& a_node)
	{
		// ShadowSceneNode::UpdateLight (SE 99708, AE 106342, called at AE 107137+0x259) walks the portal graph from the light and rewrites its
		// rooms (+0xD8), portals (+0xF0) and shared nodes (+0x108), and the rooms' light lists, which Light Limit Fix's room flags read. Without
		// this a light keeps the rooms its add found, and one added while the graph had no rooms is in none.
		const auto lights = std::exchange(keptLocals, {});
		using UpdateLight = void (*)(RE::ShadowSceneNode*, RE::BSLight*);
		static REL::Relocation<UpdateLight> updateLight{ REL::RelocationID(99708, 106342) };
		for (auto* light : lights)
			updateLight(&a_node, light);
	}

	void SelectCasters()
	{
		// Without a sun nobody writes the board, and CaptureSet copies it also when nothing is selected, so nothing of the last selection may
		// stay.
		Sun::SunBoard().valid = false;
		auto* node = SceneNode();
		auto* world = WorldCamera();
		if (!node || !world)
			return;
		LightCount() = 0;
		MaskCounter() = 0;
		InsideMask() = 0;
		ResetAccumulated(*node);
		const bool focusOn = SceneRenderer::Engine::Global<std::uint8_t>(SceneRenderer::Engine::Address::kFocusShadows) != 0 && SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kFocusTargetCount) != 0;
		FocusFound() = 0;
		keptThisFrame = 0;
		SelectSun(*node, *world, focusOn);
		AfterFullFrustum();
		keptLocals.clear();
		LightSelection::Get().Select();
		PlaceKeptLights(*node);
		node->GetRuntimeData().firstPersonShadowMask = InsideMask();
		KeptLights() = keptThisFrame;
	}

	void CaptureSet()
	{
		const Snapshot::EngineReads::CaptureScope scope;
		auto set = std::make_shared<LightSet>();
		set->sceneFrame = Scene::FrameView::Get().SceneStep();
		auto* node = SceneNode();
		set->mask = ReadMaskSettings();
		set->sun = ReadSun(node ? node->GetRuntimeData().sunShadowDirLight : nullptr);
		if (const auto* selection = node ? LightSelection::Get().Current(set->sceneFrame) : nullptr) {
			// Each kept light once, from its first slot. The selection may keep more lights than shadowLightsAccum holds, so its own copy of the
			// slots is walked.
			const SceneRenderer::Engine::ScopedMemoryContext context(EngineCameras::kMemoryContext);
			const auto& slots = selection->slots;
			set->freeSlices = SceneRenderer::Engine::Global<std::uint32_t>(Engine::Address::kShadowFreeMask);
			const bool lensFlares = LensFlaresOn() != 0;
			std::uint32_t index = 0;
			while (index < slots.size() && slots[index]) {
				auto* light = const_cast<RE::BSShadowLight*>(slots[index]);
				CS_ENGINE_READ_MARK(ShadowLights);
				const std::uint32_t before = index;
				auto& captured = set->lights.emplace_back(Engine::PrepareLightMaps(*light, index));
				if (lensFlares && light->lensFlareData)
					captured.lensFlare = RenderGraph::Engine::ImageSpace::ReadLensFlare(*light->lensFlareData);
				const auto kept = std::ranges::find(selection->locals, light, &LightSelection::Selected::light);
				if (kept != selection->locals.end()) {
					captured.order = kept->order;
					captured.portalContext = kept->portalContext;
				}
				captured.focusHost = std::ranges::find(selection->focusHosts, light) != selection->focusHosts.end();
				Local::PlaceViews(*light, captured);
				const auto& descriptors = light->GetRuntimeData().shadowmapDescriptors;
				if (const auto* camera = light->GetIsFrustumLight() && !descriptors.empty() ? descriptors[0].camera.get() : nullptr) {
					captured.hasCamera = true;
					captured.cameraWorld = camera->world;
					captured.cameraFrustum = const_cast<RE::NiCamera*>(camera)->GetRuntimeData2().viewFrustum;
				}
				if (index == before)
					++index;
			}
			if (!selection->focusHosts.empty()) {
				namespace Address = SceneRenderer::Engine::Address;
				if (const auto* targets = SceneRenderer::Engine::Global<const std::byte*>(Address::kFocusTargets)) {
					set->focusTargetCount = (std::min)(SceneRenderer::Engine::Global<std::uint32_t>(Address::kFocusTargetCount), static_cast<std::uint32_t>(set->focusTargets.size()));
					for (std::uint32_t i = 0; i < set->focusTargetCount; ++i)
						set->focusTargets[i] = SceneRenderer::Engine::At<const RE::NiAVObject*>(targets, std::size_t(i) * 16 + 8);
				}
				for (auto& light : set->lights)
					for (auto& view : light.views)
						if (view.focus)
							view.focusTarget = set->focusTargets[view.descriptor];
			}
			// The engine's masks give each light's maps back after its draw. The render side draws from the set, so they go back here, before the
			// next update's game logic can remove a light.
			for (const auto& captured : set->lights)
				ReturnShadowmaps(*const_cast<RE::BSShadowLight*>(captured.light));
			// Also when the sun casts nothing this update.
			if (const auto* sun = set->sun.light) {
				const auto* kept = set->Find(sun);
				set->sun.descriptors = kept ? kept->descriptors : ReadDescriptors(*sun);
			}
		}
		// FrameGlobals reads the main accumulator, so it gets the camera and flag the engine's RenderShadowMaps gives it.
		if (auto* main = SceneRenderer::Engine::Global<RE::BSShaderAccumulator*>(SceneRenderer::Engine::Address::kMainAccumulator); main && WorldCamera()) {
			auto* mainBytes = reinterpret_cast<std::byte*>(main);
			SceneRenderer::Engine::At<std::uint8_t>(mainBytes, 0x5C) = 1;
			SceneRenderer::Engine::At<RE::NiCamera*>(mainBytes, 0x10) = WorldCamera();
		}
		set->selection = LightSelection::Get().CopyFrame();
		set->sunFit = std::make_shared<const Sun::SunFrame>(Sun::SunBoard());
		MadeSet(std::move(set));
	}

	void AdoptShadowViews()
	{
		const auto* set = RenderSet();
		if (!set)
			return;
		std::uint32_t views = 0;
		for (const auto& light : set->lights)
			views += static_cast<std::uint32_t>(std::ranges::count_if(light.views, &Engine::DrawsCasters));
		IndirectDraws::Get().DecideShadowCoverage(views);
	}

	void RenderShadowMaps()
	{
		drawnMaps.clear();
		const auto* set = RenderSet();
		if (!set)
			return;
		for (const auto& light : set->lights)
			if (Engine::DrawLightMaps(light))
				drawnMaps.push_back(light.light);
	}

	void KeepSubmittedMaps()
	{
		const auto* set = RenderSet();
		std::erase_if(drawnMaps, [&](const RE::BSShadowLight* a_light) {
			const auto* light = set ? set->Find(a_light) : nullptr;
			return !light || std::ranges::any_of(light->views, [](const auto& a_view) {
				return Engine::DrawsCasters(a_view) && !IndirectDraws::Get().DrewShadowSlice(a_view.target, a_view.slice);
			});
		});
		NotePicks();
	}

	bool DrewMaps(const RE::BSShadowLight* a_light)
	{
		return std::ranges::find(drawnMaps, a_light) != drawnMaps.end();
	}
}
