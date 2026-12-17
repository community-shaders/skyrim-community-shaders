#pragma once

#include <cmath>

/**
* @brief The heading and elevation of a Skyrim camera rotation (RE::NiMatrix3::entry), whose columns are the camera's forward, up and
* right axes. Radians: heading from north, positive to the right; elevation positive up.
*/
namespace Util::CameraAngles
{
	/**
	* @brief The heading, also when the camera looks straight up or down. Near the vertical the forward axis has almost no horizontal
	* part, and the little it has swings with any wobble of the camera (third person's camera at its pitch limit while the player
	* sprints): a tenth of a degree sideways turns it tens of degrees. The right axis stays horizontal and holds the heading there.
	* Away from the vertical a camera roll (a shake, a head bone) turns the right axis's heading by the roll times the sine of the
	* elevation, so its weight grows with the eighth power of that sine: forward decides below about 45 degrees, the two weigh the
	* same near 57, and the right axis decides beyond about 70.
	*/
	inline float Heading(const float (&a_rotation)[3][3])
	{
		const float sin2 = a_rotation[2][0] * a_rotation[2][0];
		const float sin4 = sin2 * sin2;
		const float rightWeight = 0.01f + 2.0f * sin4 * sin4;
		const float x = a_rotation[0][0] - rightWeight * a_rotation[1][2];
		const float y = a_rotation[1][0] + rightWeight * a_rotation[0][2];
		return std::atan2(x, y);
	}

	/** @brief The elevation. Exact near the vertical too, where an arcsine of the forward axis steps by hundredths of a degree. */
	inline float Elevation(const float (&a_rotation)[3][3])
	{
		return std::atan2(a_rotation[2][0], std::hypot(a_rotation[0][0], a_rotation[1][0]));
	}
}
