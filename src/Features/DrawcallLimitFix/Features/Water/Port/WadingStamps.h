#pragma once

// No engine types, so tests/DrawcallLimitFixCPU checks it without the game.

#include <algorithm>
#include <array>
#include <cmath>

namespace DCLF::Features::Water::Port
{
	struct Sphere
	{
		std::array<float, 3> centre{};
		float radius = 0.0f;
	};

	/** @brief Whether any pixel can show a part of both spheres, whatever the camera's rotation and lens: their cones from a_eye meet. */
	inline bool ShareAPixel(const Sphere& a_left, const Sphere& a_right, const std::array<float, 3>& a_eye)
	{
		std::array<double, 3> left{}, right{};
		double leftSquared = 0.0, rightSquared = 0.0, dot = 0.0;
		for (std::size_t i = 0; i < 3; ++i) {
			left[i] = double(a_left.centre[i]) - a_eye[i];
			right[i] = double(a_right.centre[i]) - a_eye[i];
			leftSquared += left[i] * left[i];
			rightSquared += right[i] * right[i];
			dot += left[i] * right[i];
		}
		const double leftRadius = a_left.radius, rightRadius = a_right.radius;
		// From inside a sphere it can be anywhere on the screen.
		if (leftSquared <= leftRadius * leftRadius || rightSquared <= rightRadius * rightRadius)
			return true;
		// The angle between the centres is at most the sum of the cones' half angles. By cosine and without the divisions.
		const double leftTangent = std::sqrt(leftSquared - leftRadius * leftRadius);
		const double rightTangent = std::sqrt(rightSquared - rightRadius * rightRadius);
		const double limit = leftTangent * rightTangent - leftRadius * rightRadius;
		return dot >= limit - 1e-6 * std::sqrt(leftSquared * rightSquared);
	}
}
