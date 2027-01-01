#include "Check.h"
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

	/** @brief The angle of the turn between two rotations. */
	double Turn(const Rotation& a_a, const Rotation& a_b)
	{
		double sum = 0.0;
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				sum += std::pow(static_cast<double>(a_a.entry[i][j]) - a_b.entry[i][j], 2.0);
		return 2.0 * std::asin(std::min(std::sqrt(sum / 8.0), 1.0));
	}

	/** @brief A blend lies on the shortest turn between its ends: its angles to them are the blend's shares of the whole angle. */
	void BlendsAlongTheShortestTurn()
	{
		for (int from = -180; from < 180; from += 30)
			for (int to = -170; to < 180; to += 25)
				for (const double elevation : { -1.2, 0.0, 0.7 })
					for (const double roll : { 0.0, 0.4 }) {
						const auto a = Camera(from * kDegree, elevation), b = Camera(to * kDegree, -0.5 * elevation, roll);
						const double whole = Turn(a, b);
						for (const float t : { 0.0f, 0.25f, 0.5f, 0.9f, 1.0f }) {
							Rotation out;
							Util::CameraAngles::Blend(a.entry, b.entry, t, out.entry);
							const double error = std::max(std::abs(Turn(a, out) - t * whole), std::abs(Turn(out, b) - (1.0 - t) * whole));
							// Near half a turn the angle is an arcsine close to 1, which magnifies rounding.
							const bool near = error < (whole > 3.0 ? 3e-3 : 2e-5);  // false for a NaN
							if (!near && ++failures <= 20)
								std::cerr << "blend of headings " << from << " and " << to << " at " << t << " off by " << error / kDegree << " degrees\n";
						}
					}
	}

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
				// A roll of two degrees moves the heading by at most itself, and hardly at all below 45 degrees, where forward decides.
				const double rollError = Difference(Heading(Camera(heading, elevation, 2.0 * kDegree).entry), heading);
				Expect(rollError < (off >= 1.0 ? 0.2 : 2.01) * kDegree, "rolled heading", heading, elevation, rollError);
			}
	}
	BlendsAlongTheShortestTurn();
	if (failures) {
		std::cerr << failures.load() << " failures\n";
		return 1;
	}
}
