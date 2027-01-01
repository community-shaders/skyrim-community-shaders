#pragma once

// Selects the shadow casters, sets up their cameras and does the bookkeeping the shadow maps and masks read, in place of
// Main::CalculateAndDrawShadowCasterLights (AE 107132, SE 100414) and Main::RenderShadowMaps (AE 107133, SE 100415). DCLF draws nothing
// from the engine's scene lists or registered passes, so neither is filled. The selection is game-side work, and the light set (LightSet.h)
// takes its result to the render side.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <cstdint>

namespace RE
{
	class BSShadowLight;
	class NiCamera;
}

namespace DCLF::Features::Shadows::Native
{
	/**
	 * @brief Selects the sun and the local lights, and brings DCLF's owned entries up to the frame between the two. Game half. CaptureSet
	 * follows once DCLF listed the views.
	 */
	void SelectCasters();

	/**
	 * @brief Captures each kept light's shadow maps from the adopted light set, for the shadow epoch. A light whose views DCLF cannot draw
	 * casts no shadow. Render side.
	 */
	void RenderShadowMaps();

	/**
	 * @brief After the shadow epoch: of the captured lights, DrewMaps keeps those whose maps the epoch drew. If it was not submitted, the
	 * maps hold what an earlier frame drew, with that frame's cascades and another light perhaps in a slice. Render side.
	 */
	void KeepSubmittedMaps();

	/** @brief Adopts the light set's shadow view list, sets the frame's capacity and decides which views DCLF draws. Render side, before the shadow maps. */
	void AdoptShadowViews();

	/**
	 * @brief Whether this frame's shadow epoch drew a_light's maps. If not, the masks must leave its channel lit, and its descriptors may
	 * hold no target yet (a light first kept on a load's first world frame). Render side, after KeepSubmittedMaps.
	 */
	bool DrewMaps(const RE::BSShadowLight* a_light);

	/** @brief The UpdateCamera of a spot or point light. Returns whether the light is visible, a_inView as in LocalCameras.h. */
	bool UpdateLightCamera(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera, bool* a_inView = nullptr);

	/** @brief See LocalCameras.h. */
	void ReleaseLight(RE::BSShadowLight& a_light);

	/** @brief Makes a_light the frame's focus host: its focus cameras, views and accumulators. */
	void FocusHost(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera);

	/** @brief Keeps a local light: its shadowLightsAccum slot, mask index, scissor rectangle and Accumulate bookkeeping. */
	void KeepLocal(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera);

	/** @brief After the selection, places each kept light's rooms, portals and shared nodes again (the engine's UpdateLight). */
	void PlaceKeptLights(RE::ShadowSceneNode& a_node);
}
