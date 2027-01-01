#pragma once

// The shadow epoch, which draws the shadow views and the occlusion maps: its passes, and the hook on the engine's
// shadow light selection. This namespace hides SceneRenderer::Engine, so sources here name the engine access in full.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace RE
{
	class BSShadowLight;
}

namespace SceneRenderer
{
	struct ShadowView;
}

namespace DCLF::Features::Shadows::Native
{
	struct ShadowLight;
}

namespace DCLF::Features::Shadows::Engine
{
	void RegisterPasses(Api::InstallContext& a_context);

	void InstallCasterHooks();
	/**
	 * @brief Does a_light's Render bookkeeping (each descriptor's target, slice and light transform) and returns its values with what its
	 * draws need but their cameras (Local::PlaceViews). a_index advances as its Render would. On the thread that selects the casters.
	 */
	Native::ShadowLight PrepareLightMaps(RE::BSShadowLight& a_light, std::uint32_t& a_index);
	/**
	 * @brief Whether a_view has casters of its own. No object casts into the sun's volumetric copy alone, so clearing it is its whole draw.
	 */
	bool DrawsCasters(const SceneRenderer::ShadowView& a_view);
	/**
	 * @brief Captures a prepared light's views for the shadow epoch and clears its slices. False when the light gets no shadow this frame:
	 * DCLF draws no shadow views (a load's hold), or a view lacks something, which logs an error that names the light. Render thread.
	 */
	bool DrawLightMaps(const Native::ShadowLight& a_light);
	/** @brief The bookkeeping and the slice clears of a frustum or paraboloid light in a menu scene, whose maps the caller draws. Render thread. */
	void RenderMenuLight(RE::BSShadowLight& a_light, std::uint32_t& a_index);
	void PreflightCasterHooks();
}
