#pragma once

#include <cmath>

/**
* @brief The heading and elevation of a Skyrim camera rotation (RE::NiMatrix3::entry), whose columns are the camera's forward, up and
* right axes. Radians: heading from north, positive to the right; elevation positive up.
*/
namespace Util::CameraAngles
{
	/**
	* @brief The heading, also when the camera looks straight up or down. The forward axis has no horizontal part there, so what is left
	* of it is rounding noise, while the right axis stays horizontal. The right axis weighs little, because a camera roll (a shake, a
	* head bone) turns it away from the heading and leaves forward where it is: forward decides until about half a degree from the
	* vertical.
	*/
	inline float Heading(const float (&a_rotation)[3][3])
	{
		constexpr float kRightWeight = 0.01f;
		const float x = a_rotation[0][0] - kRightWeight * a_rotation[1][2];
		const float y = a_rotation[1][0] + kRightWeight * a_rotation[0][2];
		return std::atan2(x, y);
	}

	/** @brief The elevation. Exact near the vertical too, where an arcsine of the forward axis steps by hundredths of a degree. */
	inline float Elevation(const float (&a_rotation)[3][3])
	{
		return std::atan2(a_rotation[2][0], std::hypot(a_rotation[0][0], a_rotation[1][0]));
	}
}
