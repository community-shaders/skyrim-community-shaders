#pragma once

// Occlusion maps and shadow sources. Core has one shadow engine that draws all of them.
// Casters are keyed by the engine's render mode, not by source, so sources own no phase or view bit.

#include "SceneRenderer/Api/Settings.h"
#include "SceneRenderer/Api/ViewCommon.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace SceneRenderer::Api
{
	// Defined in SceneRenderer/Extensions/ShadowViews.h.
	class OcclusionTargetImport;
	class OccluderLeaf;
	class OcclusionCamera;
	class ShadowLightKept;
	class ShadowSourceCamera;
	class ShadowFocusTargets;

	/** @brief A view of the precipitation accumulator, render mode 0x1C. The order is Core's slot order. */
	enum class OcclusionMap : std::uint8_t
	{
		Sky,
		Precipitation,
		Count,
	};
	/** @brief Whether a map draws into the engine's precipitation mask or into a texture the feature imports. */
	enum class OcclusionTarget : std::uint8_t
	{
		EngineMask,
		ImportedTexture,
	};
	/** @brief Names for a map's parity list, report lines and imported target. */
	struct OcclusionLabels
	{
		std::string_view list, report, target;
	};
	/**
	 * @brief An occlusion map, DCLF's while `available` is set.
	 *
	 * - technique: pure, per walked non-LOD Lighting object. Returns the Utility technique to draw it with, or 0 if it occludes nothing.
	 *   LOD never occludes, because the engine's mask cull does not visit the LOD root.
	 * - minRadius: skip objects with a bound radius of 32 or less, matching Skylighting's size test.
	 * - floorHeight: optional. Skip objects wholly below this height, since they cannot block any probe's view of the sky.
	 * - importTarget: called once, Precipitation first, then Sky.
	 */
	struct OcclusionMapContribution
	{
		OcclusionMap map = OcclusionMap::Count;
		const bool* available = nullptr;
		ViewBits bits;
		std::uint32_t (*technique)(const OccluderLeaf& a_leaf) = nullptr;
		bool minRadius = false;
		float (*floorHeight)() = nullptr;
		OcclusionTarget target = OcclusionTarget::EngineMask;
		OcclusionLabels labels;
		void (*importTarget)(OcclusionTargetImport& a_import) = nullptr;
		void (*camera)(OcclusionCamera& a_camera) = nullptr;
	};

	/** @brief The lights whose views the shadow engine draws. Sun and Spot share the clamped render mode. Point is the paraboloid. */
	enum class ShadowSource : std::uint8_t
	{
		Sun,
		Spot,
		Point,
		Focus,
		Count,
	};
	/**
	 * @brief A shadow source. Views of a source nobody registered are not drawn.
	 * The feature computes the cameras itself, using Core's camera math in SceneRenderer/Render/Shadow/ShadowCameras.h.
	 *
	 * - camera: render thread, per view. Leaves the camera null when the source has none this frame.
	 * - lightKept: Spot and Point only. Called once per kept light at the end of light selection.
	 * - focusTargets: Focus only, optional. Render thread. Lists this frame's focus targets in the engine's order, so target i is
	 *   the one the shadow mask reads as stencil i + 1. Reads no engine state.
	 */
	struct ShadowSourceContribution
	{
		ShadowSource source = ShadowSource::Count;
		void (*camera)(ShadowSourceCamera& a_camera) = nullptr;
		void (*lightKept)(const ShadowLightKept& a_light) = nullptr;
		void (*frameStart)(std::uint32_t a_frame) = nullptr;
		void (*focusTargets)(ShadowFocusTargets& a_targets) = nullptr;
	};
}
