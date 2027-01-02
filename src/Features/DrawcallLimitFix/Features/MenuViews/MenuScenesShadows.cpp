// A loading model's shadow lights, depth pass and shadow masks in a menu scene render. UI3DSceneManager::Render (AE 52727)
// with scheme 4 and its depth pass renders the menu scene node's shadow lights (AE 52729), a depth pass into
// kMAIN's depth and the menu masks (AE 52728) before its colour pass. CS does each from the scene graph: the light loop through
// the shadow ports (Shadows/Native), each map and the depth pass as Utility draws CS computes, the masks through the shadow
// mask family. No engine render function runs.

#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/SceneWalk.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LocalCameras.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Snapshot/ShadowCameras.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "Snapshot/EngineReads.h"

#include <format>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace DCLF::Features::MenuViews::Scenes::Native
{
	namespace
	{
		/** @brief As the engine (AE 106367) on the menu scene node: every kept slot emptied, its light's mask index reset. */
		void ResetKept(RE::ShadowSceneNode& a_node)
		{
			for (auto& light : a_node.GetRuntimeData().shadowLightsAccum)
				if (light) {
					light->GetRuntimeData().maskIndex = 0xFF;
					light = nullptr;
				}
		}

		/** @brief Whether the scene's render runs the menu light loop (AE 52729): scheme 4 while iLoadingMenuShadowLightFlags is set. */
		bool RunsLightLoop(const RE::UI3DSceneManager& a_manager)
		{
			static const REL::Relocation<const std::int32_t*> shadowFlags{ RELOCATION_ID(510351, 383327) };
			return a_manager.GetSchemeData().currentlightScheme == RE::INTERFACE_LIGHT_SCHEME::kLoading && *shadowFlags.get() != 0;
		}

		/** @brief The geometry under a_root a shadow camera sees: that whose bound, and every bound above it, passes a_inside. */
		template <class Inside>
		std::vector<RE::BSGeometry*> Casters(RE::NiAVObject* a_root, const Inside& a_inside)
		{
			std::vector<RE::BSGeometry*> out;
			WalkScene(
				a_root, {}, [&](const RE::NiAVObject& a_object) { return a_inside(a_object.worldBound); },
				[&](RE::BSGeometry& a_geometry, std::int32_t) { out.push_back(&a_geometry); });
			return out;
		}

		/** @brief a_view's draw of each geometry. A draw CS cannot compute is left out and logged. */
		void AddDraws(const UtilityView& a_view, const std::vector<RE::BSGeometry*>& a_geometry, Run& a_run)
		{
			for (auto* geometry : a_geometry) {
				std::string detail;
				if (const NotDrawn why = AddUtility(a_view, *geometry, a_run, detail))
					Refuse("menu scenes", NameOf(a_view.view), LogName(*geometry), why, detail);
			}
		}

		/**
		 * @brief A kept light's maps, after its Render's bookkeeping: each descriptor's camera draws the menu geometry it sees into the
		 * slice it was given. A paraboloid's back hemisphere draws into the front's slice (RenderShadowmap binds only a descriptor that
		 * clears) and both hemispheres take every caster in the light's sphere; the parabola clip drops the other side.
		 */
		void DrawLight(RE::BSShadowLight& a_light, RE::NiAVObject* a_root, const Inputs& a_in, Run& a_run)
		{
			auto& descriptors = a_light.GetRuntimeData().shadowmapDescriptors;
			const bool parabolic = a_light.GetIsParabolicLight();
			const auto* niLight = a_light.light.get();
			if (!niLight || descriptors.empty())
				::RenderGraph::Fatal("menu scenes", "a kept menu shadow light with no light or no shadow map");
			const float radius = niLight->GetLightRuntimeData().radius.x;
			const auto& depths = CS_ENGINE_READ(Renderer, globals::game::renderer)->GetDepthStencilData().depthStencils;
			const std::uint32_t count = (std::min)(a_light.shadowMapCount, static_cast<std::uint32_t>(descriptors.size()));
			for (std::uint32_t i = 0; i < count; ++i) {
				const auto& descriptor = descriptors[i];
				const auto& bound = parabolic ? descriptors[0] : descriptor;
				auto* camera = descriptor.camera.get();
				auto* accumulator = descriptor.shaderAccumulator.get();
				const auto* data = accumulator ? &accumulator->GetRuntimeData() : nullptr;
				const auto target = static_cast<std::uint32_t>(bound.renderTarget);
				if (!camera || !data || target != static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS) || bound.shadowmapIndex >= kMaxShadowSlices)
					::RenderGraph::Fatal("menu scenes", std::format("a menu shadow map CS cannot draw (camera {}, accumulator {}, target {}, slice {})", camera != nullptr,
															data != nullptr, target, bound.shadowmapIndex));
				UtilityView view;
				view.view = View::MenuShadow;
				view.renderMode = static_cast<std::uint32_t>(data->renderMode);
				view.eye = camera->world.translate;
				if (parabolic)
					view.parabola = { 1.0f / radius, i == 1 ? -1.0f : 1.0f };
				view.slice = bound.shadowmapIndex;
				view.textureTransformBuffer = a_in.material.vanilla.textureTransformBuffer;
				std::uint32_t width = 0, height = 0;
				if (auto* texture = REX::W32::AsReal(depths[target].texture)) {
					D3D11_TEXTURE2D_DESC desc{};
					texture->GetDesc(&desc);
					width = desc.Width;
					height = desc.Height;
				}
				ShadowCameras::Camera matrices;
				ShadowCameras::CameraMatrices(*camera, matrices);
				view.viewport.rect = ShadowCameras::Viewport(matrices.port, width, height);
				view.viewport.depthRange = { 0.0f, 1.0f };
				UtilityFrameRows(matrices, view.frame);
				std::vector<RE::BSGeometry*> casters;
				if (parabolic) {
					const auto& centre = niLight->world.translate;
					casters = Casters(a_root, [&](const RE::NiBound& a_bound) {
						const auto d = a_bound.center - centre;
						const float reach = radius + a_bound.radius;
						return d.x * d.x + d.y * d.y + d.z * d.z <= reach * reach;
					});
				} else {
					ShadowCameras::Planes planes;
					ShadowCameras::FrustumPlanes(camera->GetRuntimeData2().viewFrustum, camera->world, planes);
					casters = Casters(a_root, [&](const RE::NiBound& a_bound) {
						return ShadowCameras::SphereInside({ a_bound.center.x, a_bound.center.y, a_bound.center.z }, a_bound.radius, planes);
					});
				}
				AddDraws(view, casters, a_run);
			}
		}
	}

	void RenderShadowsAndDepth(const RE::UI3DSceneManager& a_manager, const RE::NiCamera& a_camera, RE::NiAVObject* a_root, const Inputs& a_in,
		std::span<const ScenePass> a_passes)
	{
		auto* node = CS_ENGINE_READ(ShaderManagerState, RE::BSShaderManager::State::GetSingleton()).shadowSceneNode[1];
		if (!node)
			::RenderGraph::Fatal("menu scenes", "a loading model's render with no menu scene node");

		// The menu light loop: the first four active shadow lights whose camera update passes are kept, each with the next mask channel, its
		// scissor and its Accumulate bookkeeping; the others return their maps.
		auto shadows = std::make_shared<Run>();
		shadows->view = View::MenuShadow;
		if (RunsLightLoop(a_manager)) {
			ResetKept(*node);
			std::uint32_t count = 0, kept = 0;
			for (const auto& pointer : node->GetRuntimeData().activeShadowLights) {
				auto* light = pointer.get();
				if (!light)
					continue;
				if (kept < kMaxShadowSlices && Shadows::Native::UpdateLightCamera(*light, a_camera)) {
					// The engine's keep (AE 106365) with one slot. The slots are empty, and count grows with every kept light. The world's
					// keep (NativeCasters) also tells DCLF's frame driver, but a menu light is no DCLF view.
					if (auto& slots = node->GetRuntimeData().shadowLightsAccum; count < slots.size())
						slots[count] = light;
					light->GetRuntimeData().maskIndex = kept;
					Shadows::Native::ProjectLightRect(*light, a_camera, count);
					Shadows::Native::AccumulateBookkeeping(*light, count);
					++kept;
				} else
					Shadows::Native::ReturnShadowmaps(*light);
			}
			// Each kept light's Render, walked as the engine's loop walks the kept array, then its maps.
			const auto& accumulated = node->GetRuntimeData().shadowLightsAccum;
			std::uint32_t index = 0;
			while (index < accumulated.size() && accumulated[index]) {
				auto* light = accumulated[index];
				const std::uint32_t before = index;
				Shadows::Engine::RenderMenuLight(*light, index);
				if (index == before)
					++index;
				DrawLight(*light, a_root, a_in, *shadows);
			}
		}
		SceneDraws::HandDraws(std::move(shadows));

		// The depth pass (StartAccumulating with flags | 0x20) into kMAIN's depth, with no colour target bound.
		auto depth = std::make_shared<Run>();
		depth->view = View::MenuDepth;
		UtilityView view;
		view.view = View::MenuDepth;
		view.eye = a_in.eye;
		view.textureTransformBuffer = a_in.material.vanilla.textureTransformBuffer;
		view.viewport = MenuViewport(kMainTarget, DrawState{});
		FrameRows(a_in, view.frame);
		std::vector<RE::BSGeometry*> geometry;
		for (const auto& pass : a_passes)
			if (pass.kind == ScenePass::Kind::Own)
				geometry.push_back(pass.geometry);
		AddDraws(view, geometry, *depth);
		SceneDraws::HandDraws(std::move(depth));

		// The menu masks (AE 52728) from the kept lights, the depth pass's depth and the menu camera.
		ShadowMask::DrawMenuMasks(a_in.eye);
	}

	void DimShadowLights(const RE::UI3DSceneManager& a_manager, const RE::NiCamera& a_camera)
	{
		if (!RunsLightLoop(a_manager) || !a_manager.GetRuntimeData().shadowSceneNode)
			return;
		std::uint32_t kept = 0;
		for (const auto& light : a_manager.GetRuntimeData().shadowSceneNode->GetRuntimeData().activeShadowLights)
			if (light && kept < kMaxShadowSlices && Shadows::Native::UpdateLightCamera(*light, a_camera))
				++kept;
	}
}
