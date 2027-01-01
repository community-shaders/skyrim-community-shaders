#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <array>
#include <cstdint>

namespace RE
{
	class BSShadowDirectionalLight;
	class NiCamera;
}

namespace Snapshot
{
	struct CameraView;
}

namespace DCLF::Features::Shadows::Sun
{
	struct SunFrame;
	struct SunInputs;
}

namespace DCLF::Features::Shadows::Native
{
	/**
	 * @brief Fits the sun's cascades to a_view, of which it reads the position, rotation and frustum. Each cascade is a square that stays still
	 * while the camera turns (SquareAround). The game side
	 * fits them to the world camera and the render side to the camera it draws with, which late look and the presentation blend turn and
	 * move away from that one. Reads only its arguments and leaves sceneFrame unset.
	 */
	Sun::SunFrame FitSun(const Sun::SunInputs& a_inputs, const Snapshot::CameraView& a_view);

	/**
	 * @brief Port of BSShadowDirectionalLight::UpdateCamera (vtable slot 0x10; AE 108496, SE 101499), which fits the sun's cascades to
	 * a_viewCamera and writes the same fields in place. Game side.
	 * @param a_out The fit. Left as it was when the light is hidden, where the engine does nothing either.
	 * @return Whether it fitted.
	 */
	bool UpdateSunCamera(RE::BSShadowDirectionalLight& a_light, const RE::NiCamera& a_viewCamera, Sun::SunFrame& a_out);
}
