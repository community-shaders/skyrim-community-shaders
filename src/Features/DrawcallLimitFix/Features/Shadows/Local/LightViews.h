#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace RE
{
	class BSShadowLight;
}

namespace DCLF::Features::Shadows::Native
{
	struct ShadowLight;
}

namespace DCLF::Features::Shadows::Local
{
	/**
	 * @brief Gives each of a_out's views its camera and the planes its cull tests, from the cameras the selection aimed for a_light. Game
	 * half, once a_out's own values are read. The sun's cascades take the fit's (Sun::SunBoard).
	 */
	void PlaceViews(RE::BSShadowLight& a_light, Native::ShadowLight& a_out);
}
