// The frame's shadow light selection and shadow maps (see NativeCasters.h). Ports of Main::CalculateAndDrawShadowCasterLights
// (AE 0x1414cbb90, SE 0x1412e2660 with its sun part 0x1412e2e10), CalculateActiveShadowCasterLights (AE 0x1414cc570, SE 0x1412e2f60; its
// loop is LightSelection's) and Main::RenderShadowMaps (AE 0x1414cbff0, SE 0x1412e2a60).
// Of those functions' work only what DCLF or the game reads is here: DCLF draws every shadow view from its own tables, so no light's
// casters are culled or registered, and the main camera's scene lists are neither built nor registered. The game-visible effects of the
// main culls are Snapshot/SideEffects.h's. The selection and the shadow maps' bookkeeping run in the game half and hand the render side
// the light set (LightSet.h); RenderShadowMaps reads only the set.

#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"

#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Local/FocusViews.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Local/LightViews.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LocalCameras.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunCamera.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ShadowEpochs.h"
#include "Features/DrawcallLimitFix/Core/Handoff/EntryOwnership.h"
#include "Features/DrawcallLimitFix/Core/Handoff/ShadowViews.h"
#include "Features/DrawcallLimitFix/Core/Render/FrameDriver.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Snapshot/EngineReads.h"
#include "State.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace DCLF::Features::Shadows::Native
{
	namespace
	{
		std::uint32_t keptThisFrame = 0;                  // game side, inside SelectCasters
		std::vector<RE::BSShadowLight*> keptLocals;       // game side: the local lights KeepLocal kept this selection
		std::vector<const RE::BSShadowLight*> drawnMaps;  // render side: the lights RenderShadowMaps drew this frame

		template <class T>
		T& Global(std::uint64_t a_se, std::uint64_t a_ae)
		{
			return *reinterpret_cast<T*>(REL::RelocationID(a_se, a_ae).address());
		}

		// The selection's globals (AE address).
		std::uint32_t& LightCount() { return DCLF::Engine::Global<std::uint32_t>(DCLF::Engine::Address::kShadowLightCount); }
		std::uint32_t& MaskCounter() { return Global<std::uint32_t>(528092, 415037); }  // 0x14338c908: the next mask index
		std::uint32_t& InsideMask() { return DCLF::Engine::Global<std::uint32_t>(DCLF::Engine::Address::kShadowInsideMask); }
		std::uint8_t& FocusFound() { return Global<std::uint8_t>(528096, 415041); }                 // 0x14338c912
		std::uint32_t& KeptLights() { return Global<std::uint32_t>(528090, 415035); }               // 0x14338c900: gLastFrameEnabledShadowCasterLightCount
		RE::BSShadowLight*& LastFocusHost() { return Global<RE::BSShadowLight*>(528315, 415267); }  // 0x1433dcfb8
		std::uint8_t& LensFlaresOn() { return Global<std::uint8_t>(513349, 391128); }               // 0x142033658: lens flares are on
		RE::ShadowSceneNode* SceneNode() { return DCLF::Engine::Global<RE::ShadowSceneNode*>(DCLF::Engine::Address::kShadowSceneNode); }

		constexpr std::uint32_t kMemoryContext = 0x1D;  // the TLS memory context the shadow lights' Render runs under

		/** @brief The target of the rel32 CALL at a_site: the engine's function, or whatever hook sits on that call. */
		template <class F>
		F CallTarget(std::uint64_t a_se, std::uint64_t a_ae, std::ptrdiff_t a_seOffset, std::ptrdiff_t a_aeOffset)
		{
			const auto site = REL::RelocationID(a_se, a_ae).address() + (REL::Module::IsAE() ? a_aeOffset : a_seOffset);
			const auto rel = *reinterpret_cast<const std::int32_t*>(site + 1);
			return reinterpret_cast<F>(site + 5 + rel);
		}

		using AfterFullFrustumFn = void (*)(RE::ShadowSceneNode*, void*);

		/** @brief FUN_1414a4030 (AE 106367): every shadowLightsAccum slot emptied, its light's mask index reset. */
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

		/** @brief FUN_1414a3fb0 (AE 106365): a_light into a_slots slots from a_first. A light it displaces loses its mask index. */
		void Keep(RE::ShadowSceneNode& a_node, RE::BSShadowLight* a_light, std::uint32_t a_first, std::uint32_t a_slots)
		{
			auto& accumulated = a_node.GetRuntimeData().shadowLightsAccum;
			for (std::uint32_t slot = a_first; slot < a_first + a_slots && slot < accumulated.size(); ++slot) {
				if (auto* old = accumulated[slot]; old && old != a_light)
					old->GetRuntimeData().maskIndex = 0xFF;
				accumulated[slot] = a_light;
			}
			FrameDriver::Get().ShadowCasterKept(a_light, a_first, a_slots);
		}

		SunFit lastFit;  // game side: the sun trace's record of this update's sun camera, copied into the set

		/** @brief The sun trace's record: the view camera a_world the cascades were just fitted to, and what the fit left on a_sun. */
		void ReadFit(RE::BSShadowDirectionalLight& a_sun, RE::NiCamera& a_world)
		{
			static const float* viewShadowDistance = reinterpret_cast<const float*>(REL::RelocationID(528314, 415263).address());
			auto& fit = lastFit;
			const std::uint64_t serial = fit.serial + 1;
			fit = {};
			fit.serial = serial;
			fit.valid = true;
			const auto& r = a_world.world.rotate.entry;
			const auto& e = a_world.world.translate;
			const auto& l = a_world.previousWorld.translate;
			fit.eye = { e.x, e.y, e.z };
			fit.lastEye = { l.x, l.y, l.z };
			fit.dir = { r[0][0], r[1][0], r[2][0] };
			fit.up = { r[0][1], r[1][1], r[2][1] };
			fit.right = { r[0][2], r[1][2], r[2][2] };
			fit.frustum = a_world.GetRuntimeData2().viewFrustum;
			fit.viewShadowDistance = *viewShadowDistance;
			if (const auto* light = a_sun.light.get()) {
				const auto& lr = light->world.rotate.entry;
				fit.lightDir = { lr[0][0], lr[1][0], lr[2][0] };
			}
			const auto& sun = a_sun.GetShadowDirectionalLightRuntimeData();
			fit.sunUpdate = sun.sunUpdate;
			fit.sunUpdateMode = sun.sunUpdateMode;
			auto& descriptors = a_sun.GetRuntimeData().shadowmapDescriptors;
			for (std::uint32_t i = 0; i < a_sun.shadowMapCount && i < fit.cascades.size() && i < descriptors.size(); ++i) {
				auto& descriptor = descriptors[i];
				auto& cascade = fit.cascades[i];
				if (!descriptor.camera)
					continue;
				auto& camera = *descriptor.camera;
				const auto& ce = camera.world.translate;
				const auto& cr = camera.world.rotate.entry;
				cascade.eye = { ce.x, ce.y, ce.z };
				if (i == 0)
					fit.sunDir = { cr[0][0], cr[1][0], cr[2][0] };
				cascade.frustum = camera.GetRuntimeData2().viewFrustum;
				static_assert(sizeof(cascade.port) == sizeof(descriptor.port));
				std::memcpy(cascade.port.data(), &descriptor.port, sizeof(cascade.port));
				// ShadowmapDescriptor::unitsPerTexel (+0xCC): CommonLib says uint32, the engine stores a float.
				cascade.unitsPerTexel = *reinterpret_cast<const float*>(reinterpret_cast<const std::byte*>(&descriptor) + 0xCC);
			}
		}

		RE::NiCamera* WorldCamera()
		{
			const auto* graph = DCLF::Engine::Global<const std::byte*>(DCLF::Engine::Address::kWorldSceneGraph);
			return graph ? DCLF::Engine::At<RE::NiCamera*>(graph, 0x128) : nullptr;
		}

		/** @brief The sun's part of the selection (107132's first branch) and of CalculateActive's start. */
		void SelectSun(RE::ShadowSceneNode& a_node, RE::NiCamera& a_world, bool a_focusOn)
		{
			auto* sun = a_node.GetRuntimeData().sunShadowDirLight;
			if (DCLF::Engine::Global<std::uint8_t>(DCLF::Engine::Address::kSunOff)) {
				if (sun)
					ReturnShadowmaps(*sun);
				return;
			}
			if (!sun)
				return;
			auto& data = sun->GetRuntimeData();
			data.drawFocusShadows = a_focusOn;
			UpdateSunCamera(*sun, a_world);
			Sun::SunViews::Get().Update(sun, a_world);
			if (SunTraceActive())
				ReadFit(*sun, a_world);
			if (a_focusOn) {
				UpdateFocusCameras(*sun, a_world);
				Local::FocusViews::Get().Update(sun);
				FocusFound() = 1;
			}
			Keep(a_node, sun, LightCount(), sun->shadowMapCount);
			++keptThisFrame;
			data.maskIndex = MaskCounter()++;
			InsideMask() |= 1u << (LightCount() & 31);
			// CalculateActive's sun: the cascades' bookkeeping, the focus accumulators, the lens flare.
			AccumulateBookkeeping(*sun, LightCount(), 0);
			if (a_focusOn) {
				FrameDriver::Get().ShadowFocusAccumulating(sun, true);
				PrepareFocusAccumulators(*sun);
				FrameDriver::Get().ShadowFocusAccumulating(sun, false);
				data.drawFocusShadows = true;
				FocusFound() = 1;
				LastFocusHost() = nullptr;
			}
		}

		/**
		 * @brief 107132's call right after the full-frustum cull (AE 106323, the culling globals the frame reads), through the call site, so
		 * another plugin's hook on that call still runs.
		 */
		void AfterFullFrustum()
		{
			CallTarget<AfterFullFrustumFn>(100414, 107132, 0x4B, 0x15A)(SceneNode(), DCLF::Engine::Global<void**>(DCLF::Engine::Address::kListProcesses)[0]);
		}
	}

	bool UpdateLightCamera(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera, bool* a_inView)
	{
		if (a_light.GetIsDirectionalLight()) {
			const bool visible = UpdateSunCamera(static_cast<RE::BSShadowDirectionalLight&>(a_light), a_worldCamera);
			Sun::SunViews::Get().Update(&a_light, a_worldCamera);
			if (a_inView)
				*a_inView = visible;
			return visible;
		}
		if (a_light.GetIsParabolicLight())
			return UpdateParabolicCamera(static_cast<RE::BSShadowParabolicLight&>(a_light), a_worldCamera, a_inView);
		if (a_light.GetIsFrustumLight())
			return UpdateFrustumCamera(static_cast<RE::BSShadowFrustumLight&>(a_light), a_worldCamera, a_inView);
		return false;
	}

	void FocusHost(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera)
	{
		UpdateFocusCameras(a_light, a_worldCamera);
		Local::FocusViews::Get().Update(&a_light);
		FrameDriver::Get().ShadowFocusAccumulating(&a_light, true);
		PrepareFocusAccumulators(a_light);
		FrameDriver::Get().ShadowFocusAccumulating(&a_light, false);
		a_light.GetRuntimeData().drawFocusShadows = true;
		FocusFound() = 1;
		LastFocusHost() = &a_light;
	}

	void KeepLocal(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera, std::uint32_t a_kept)
	{
		auto* node = SceneNode();
		const std::uint32_t first = LightCount();
		Keep(*node, &a_light, first, 1);
		++keptThisFrame;
		keptLocals.push_back(&a_light);
		a_light.GetRuntimeData().maskIndex = MaskCounter()++;
		ProjectLightRect(a_light, a_worldCamera, first);
		AccumulateBookkeeping(a_light, LightCount(), a_kept);
	}

	void PlaceKeptLights(RE::ShadowSceneNode& a_node)
	{
		// CalculateActiveShadowCasterLights places each kept shadow light again every frame (ShadowSceneNode::UpdateLight, SE 99708,
		// AE 106342, called at AE 0x1414cc7c9): PlaceShadowLight walks the portal graph from the light and rewrites its rooms (+0xD8),
		// portals (+0xF0) and shared nodes (+0x108), and the rooms' light lists. Light Limit Fix's room flags read those lists, so
		// without this a light keeps the rooms its add found, which depend on load order (a light added while the graph had no rooms
		// is not placed at all).
		const auto lights = std::exchange(keptLocals, {});
		using UpdateLight = void (*)(RE::ShadowSceneNode*, RE::BSLight*);
		static REL::Relocation<UpdateLight> updateLight{ REL::RelocationID(99708, 106342) };
		const bool history = Features::Portals::History::Active();
		for (auto* light : lights)
			if (light) {
				updateLight(&a_node, light);
				// The capture's portal history: the rooms the placement left, beside the selection's row.
				if (history)
					Features::Portals::History::NotePlaced(light, Features::Portals::History::EngineRooms(light));
			}
	}

	void SelectCasters()
	{
		auto* node = SceneNode();
		auto* world = WorldCamera();
		if (!node || !world)
			return;
		LightCount() = 0;
		MaskCounter() = 0;
		InsideMask() = 0;
		ResetAccumulated(*node);
		const bool focusOn = DCLF::Engine::Global<std::uint8_t>(DCLF::Engine::Address::kFocusShadows) != 0 && DCLF::Engine::Global<std::uint32_t>(DCLF::Engine::Address::kFocusTargetCount) != 0;
		FocusFound() = 0;
		keptThisFrame = 0;
		lastFit.valid = false;
		SelectSun(*node, *world, focusOn);
		EntryOwnership::Get().Update();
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
		auto* node = SceneNode();
		set->mask = ReadMaskSettings();
		set->sun = ReadSun(node ? node->GetRuntimeData().sunShadowDirLight : nullptr);
		if (const auto* selection = node ? LightSelection::Get().Current(Scene::FrameView::Get().SceneStep()) : nullptr) {
			// The light walk RenderShadowMaps and the masks make: each kept light once, from its first slot. The selection may keep more
			// lights than shadowLightsAccum holds, so its own copy of the slots is walked.
			const DCLF::Engine::ScopedMemoryContext context(kMemoryContext);
			std::vector<RE::BSShadowLight*> slots;
			for (const auto* light : selection->slots)
				slots.push_back(const_cast<RE::BSShadowLight*>(light));
			set->freeSlices = Global<std::uint32_t>(513748, 391715);  // 0x142035798: the free slices of kSHADOWMAPS
			const bool lensFlares = LensFlaresOn() != 0;
			std::uint32_t index = 0;
			while (index < slots.size() && slots[index]) {
				auto* light = slots[index];
				CS_ENGINE_READ_MARK(ShadowLights, CapturePoint);
				const std::uint32_t before = index;
				auto& captured = set->lights.emplace_back(Engine::PrepareLightMaps(*light, index));
				// The selection queues a kept light with lens flare data for the gather (AE 0x1414cec70).
				if (lensFlares)
					captured.lensFlare = light->lensFlareData;
				const auto kept = std::ranges::find(selection->locals, light, &LightSelection::Selected::light);
				captured.order = kept != selection->locals.end() ? kept->order : 0;
				const auto& descriptors = light->GetRuntimeData().shadowmapDescriptors;
				if (const auto* camera = light->GetIsFrustumLight() && !descriptors.empty() ? descriptors[0].camera.get() : nullptr) {
					captured.hasCamera = true;
					captured.cameraWorld = camera->world;
					captured.cameraFrustum = const_cast<RE::NiCamera*>(camera)->GetRuntimeData2().viewFrustum;
				}
				if (index == before)
					++index;
			}
			// The masks' loop gave each light's maps back after its draw, drawn or not. The render side draws from the set's values, so the
			// slices go back here, before the next update's game logic can remove a light.
			for (const auto& captured : set->lights)
				ReturnShadowmaps(*const_cast<RE::BSShadowLight*>(captured.light));
			// The sun's descriptors as the bookkeeping left them, for the cascade record, also when the sun casts nothing this update.
			if (const auto* sun = set->sun.light) {
				const auto* kept = set->Find(sun);
				set->sun.descriptors = kept ? kept->descriptors : ReadDescriptors(*sun);
			}
		}
		// The main accumulator keeps the camera and flag RenderShadowMaps gave it before RenderWorld's batches. Its registration jobs
		// are not run: native draws nothing from the main camera's registered passes, so the engine's batch calls that still mark CS's
		// stage points find nothing to draw.
		if (auto* main = DCLF::Engine::Global<RE::BSShaderAccumulator*>(DCLF::Engine::Address::kMainAccumulator); main && WorldCamera()) {
			auto* mainBytes = reinterpret_cast<std::byte*>(main);
			DCLF::Engine::At<std::uint8_t>(mainBytes, 0x5C) = 1;
			DCLF::Engine::At<RE::NiCamera*>(mainBytes, 0x10) = WorldCamera();
		}
		// The selection's working storage stays in the game half; the render side reads copies.
		set->boards.views = std::make_shared<const ShadowViews>(ShadowViews::Get());
		set->boards.selection = LightSelection::Get().CopyFrame();
		set->boards.sun = std::make_shared<const Sun::SunFrame>(Sun::SunBoard());
		set->boards.lights = std::make_shared<const Local::LightFrame>(Local::LightsBoard());
		set->boards.focus = std::make_shared<const Local::FocusFrame>(Local::FocusBoard());
		set->fit = lastFit;
		MadeSet(std::move(set));
	}

	void AdoptShadowViews()
	{
		const auto* set = RenderSet();
		if (!set || !set->boards.views)
			return;
		auto& views = ShadowViews::Get();
		views.AdoptList(*set->boards.views);
		views.SetViewCapacity(IndirectDraws::Get().ShadowViewCapacity());
		if (const auto* epochs = Extensions::ShadowEpochs())
			epochs->beforeShadowCasters();
		views.CoverAdopted();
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
		NotePicks();
		if (SunTraceActive())
			TraceSunMaps();
	}

	bool DrewMaps(const RE::BSShadowLight* a_light)
	{
		return std::ranges::find(drawnMaps, a_light) != drawnMaps.end();
	}
}
