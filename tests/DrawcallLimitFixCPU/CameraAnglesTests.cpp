#include "Utils/CameraAngles.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <numbers>

namespace
{
	constexpr double kPi = std::numbers::pi;
	constexpr double kDegree = kPi / 180.0;

	/** @brief A camera rotation as the game holds it: the columns are forward, up and right. */
	struct Rotation
	{
		float entry[3][3];
	};

	Rotation Camera(double a_heading, double a_elevation, double a_roll = 0.0)
	{
		const double sh = std::sin(a_heading), ch = std::cos(a_heading), se = std::sin(a_elevation), ce = std::cos(a_elevation);
		const double forward[3]{ sh * ce, ch * ce, se }, up[3]{ -sh * se, -ch * se, ce }, right[3]{ ch, -sh, 0.0 };
		const double cr = std::cos(a_roll), sr = std::sin(a_roll);
		Rotation out;
		for (int i = 0; i < 3; ++i) {
			out.entry[i][0] = static_cast<float>(forward[i]);
			out.entry[i][1] = static_cast<float>(up[i] * cr - right[i] * sr);
			out.entry[i][2] = static_cast<float>(right[i] * cr + up[i] * sr);
		}
		return out;
	}

	double Difference(double a_a, double a_b)
	{
		return std::abs(std::remainder(a_a - a_b, 2.0 * kPi));
	}

	int failures = 0;

	void Expect(bool a_ok, const char* a_what, double a_heading, double a_elevation, double a_error)
	{
		if (a_ok || ++failures > 20)
			return;
		std::cerr << a_what << ": heading " << a_heading / kDegree << ", elevation " << a_elevation / kDegree << ", off by " << a_error / kDegree << " degrees\n";
	}
}

int main()
{
	using namespace Util::CameraAngles;
	// Distances from the vertical in radians, exactly on it and a little past it (a float pi / 2 is past it) included.
	constexpr double kOff[]{ -1e-6, -4.4e-8, 0.0, 1e-8, 1e-7, 1e-6, 1e-5, 1e-4, 1e-3, 0.01, 0.1, 0.5, 1.0, kPi / 2 };
	for (int degree = -180; degree < 180; ++degree) {
		const double heading = degree * kDegree;
		for (const double side : { -1.0, 1.0 })
			for (const double off : kOff) {
				const double elevation = side * (kPi / 2 - off);
				const auto camera = Camera(heading, elevation);
				const double headingError = Difference(Heading(camera.entry), heading);
				Expect(headingError < 2e-5, "heading", heading, elevation, headingError);
				const double elevationError = std::abs(Elevation(camera.entry) - elevation);
				Expect(elevationError < 3e-6, "elevation", heading, elevation, elevationError);
				// A roll of two degrees moves the heading by at most itself, and hardly at all away from the vertical.
				const double rollError = Difference(Heading(Camera(heading, elevation, 2.0 * kDegree).entry), heading);
				Expect(rollError < (off >= 0.1 ? 0.2 : 2.01) * kDegree, "rolled heading", heading, elevation, rollError);
			}
	}
	if (failures) {
		std::cerr << failures << " failures\n";
		return 1;
	}
	std::cout << "camera angles: passed\n";
	return 0;
}
