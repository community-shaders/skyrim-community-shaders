#pragma once

// Light Limit Fix's local shadow cache follows the shadow views DCLF's shadow epoch draws. This is what it reads of them, and
// what DCLF's light selection asks of its caster rotation. Light Limit Fix includes it without the rest of DCLF's API.

#include <cstdint>
#include <memory>
#include <span>
#include <vector>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace RE
{
	class BSShadowLight;
}

namespace DCLF::Integrations::LightLimitFix
{
	/** @brief A local spot or point light's first shadow view that DCLF's shadow epoch draws this frame. */
	struct LocalShadowView
	{
		const RE::BSShadowLight* light = nullptr;
		std::uint32_t target = 0;  // RE::RENDER_TARGETS_DEPTHSTENCIL, kSHADOWMAPS for every local light
		std::uint32_t slice = 0;   // the array slice the view draws into
	};

	/**
	 * @brief Render thread, from Main::RenderShadowMaps' return (EarlyPrepass) to the next frame's light selection.
	 * The local lights whose first view this frame's submitted shadow epochs draw, once each, in the engine's order. Focus views,
	 * views DCLF does not draw or could not draw yet, and lights past their first descriptor are left out: the slice of a view that
	 * was not drawn holds no depth of its light. Empty when DCLF draws no shadow views this frame or its selection has not run this frame.
	 */
	void DrawnLocalShadowViews(std::vector<LocalShadowView>& a_out);

	/**
	 * @brief Render thread, at the render pick: the lights of a_candidates (the game half's candidates the drawn camera sees) that
	 * draw shadow maps this frame, best first, at most a_room: a_required first (of a_candidates: the focus host, which always
	 * draws), then the rest in the order of Light Limit Fix's caster rotation. a_refused: the
	 * lights the game half refused (their own tests or no room shared), which the rotation leaves out. False without the rotation
	 * (Light Limit Fix's local shadows off, or its cache without slots): the pick keeps the engine's order.
	 */
	bool PickRotatedShadowLights(std::span<const RE::BSShadowLight* const> a_candidates, std::span<const RE::BSShadowLight* const> a_required,
		std::span<const RE::BSShadowLight* const> a_refused, std::uint32_t a_room, std::vector<const RE::BSShadowLight*>& a_out);

	/**
	 * @brief Any thread, for the game half's candidates: the shadow lights in the caster rotation's order as the render thread
	 * last published it (after a frame's copies), best first; lights it would not draw are left out. Null without the rotation.
	 * Lights are keys only.
	 */
	std::shared_ptr<const std::vector<const RE::BSShadowLight*>> ShadowLightRotation();
}
