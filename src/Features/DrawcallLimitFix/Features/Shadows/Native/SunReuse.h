#pragma once

// Reuse of the sun's far shadow cascades between render frames, the graph modes' counterpart of D3D11's ShadowCascadeCacheFix.

#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunCamera.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>

namespace DCLF::Features::Shadows::Native
{
	/** @brief What ReuseSun decided for each cascade. Neither flag: the cascade is drawn as RefitSun left it. */
	struct SunReuse
	{
		std::array<bool, 3> placed{};  // drawn this frame, into a wider box that later frames may reuse
		std::array<bool, 3> reused{};  // not drawn: its map keeps an earlier frame's draw

		bool Any() const { return placed[1] || placed[2] || reused[1] || reused[2]; }
	};

	/** @brief How many render frames a cascade's map may be reused before it is drawn again, nearest cascade first; 0 is never reused.
	 * The same as D3D11's. It bounds how far a moving caster's shadow lags. */
	inline constexpr std::array<std::uint32_t, 3> kSunReuseFrames{ 0, 8, 16 };

	/**
	 * @brief Decides which of the sun's cascades this render frame draws. A far cascade is drawn into a texel-snapped square around
	 * its slice's bounding sphere, a little wider than the sphere, and its map is then reused. A reused cascade gets the camera
	 * and light transform its map was drawn with, so every reader of the board and the transforms samples the map correctly.
	 *
	 * Each frame tests the slice of the camera it draws with against the map's box. A slice that is not wholly inside redraws the
	 * cascade in that same frame, as does a sun that turned by about a texel, a map whose draw was not submitted, a new sun light, a
	 * load and a teleport. Interiors reuse nothing: Interior Sun's window entry maps are drawn with a cascade's casters and belong to
	 * that frame's draw (WindowEntries.cpp), so a kept map would lose its windows. Render side, once a frame.
	 * @param a_light The sun's light, a key.
	 * @param a_drawn The render frame's camera.
	 * @param a_board The frame's board, refitted to a_drawn. The cascades named by the result are rewritten.
	 * @param a_transforms Written with the light transform of each cascade the result names.
	 * @param a_transformCount How many cascades have a light transform.
	 */
	SunReuse ReuseSun(const RE::BSShadowLight* a_light, const Snapshot::CameraView& a_drawn, Sun::SunFrame& a_board, CascadeTransforms& a_transforms,
		std::uint32_t a_transformCount);

	/** @brief Render side: a frame without a sun fit. Every cascade is drawn again when the sun returns. */
	void ForgetSunMaps();

	/** @brief Any thread: turns the reuse on or off from the next frame (the test command dclf:sun-reuse). CS_DCLF_SUN_REUSE=0 starts it off. */
	void SetSunReuse(bool a_on);
}
