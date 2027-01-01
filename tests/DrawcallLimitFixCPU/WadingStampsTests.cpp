// The claimed water a wading mask gets stamps from: every tile that shares a pixel with the wading shape, against rays through both.
#include "Check.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WadingStamps.h"

#include <cstdint>
#include <random>

using namespace DCLF::Features::Water::Port;

namespace
{
	using Vector = std::array<double, 3>;

	double Dot(const Vector& a_left, const Vector& a_right)
	{
		return a_left[0] * a_right[0] + a_left[1] * a_right[1] + a_left[2] * a_right[2];
	}

	/** @brief Whether a ray from the eye along a unit direction meets the sphere in front of it. */
	bool Hits(const Vector& a_direction, const Sphere& a_sphere, const std::array<float, 3>& a_eye)
	{
		const Vector to{ double(a_sphere.centre[0]) - a_eye[0], double(a_sphere.centre[1]) - a_eye[1], double(a_sphere.centre[2]) - a_eye[2] };
		const double squared = Dot(to, to), along = Dot(to, a_direction), radius = a_sphere.radius;
		if (squared <= radius * radius)
			return true;
		return along > 0.0 && squared - along * along <= radius * radius;
	}
}

int main()
{
	std::mt19937 random(7);
	std::uniform_real_distribution<float> place(-4000.0f, 4000.0f), size(20.0f, 1500.0f);
	std::normal_distribution<double> normal;
	std::uint32_t shared = 0, apart = 0;
	for (int i = 0; i < 4000; ++i) {
		const std::array<float, 3> eye{ place(random) + 90000.0f, place(random) - 60000.0f, place(random) };
		const Sphere tile{ { eye[0] + place(random), eye[1] + place(random), eye[2] + place(random) }, size(random) };
		const Sphere wading{ { eye[0] + place(random), eye[1] + place(random), eye[2] + place(random) }, size(random) * 0.2f };
		const bool found = ShareAPixel(tile, wading, eye);
		Require(found == ShareAPixel(wading, tile, eye), "the order of the spheres matters");
		bool ray = false;
		// Rays into the wading shape, as its mask's pixels are.
		for (int r = 0; r < 400 && !ray; ++r) {
			Vector to{};
			for (std::size_t c = 0; c < 3; ++c)
				to[c] = double(wading.centre[c]) + normal(random) * wading.radius * 0.6 - eye[c];
			const double length = std::sqrt(Dot(to, to));
			for (auto& c : to)
				c /= length;
			ray = Hits(to, wading, eye) && Hits(to, tile, eye);
		}
		Require(found || !ray, "a tile under a wading pixel is left out");
		++(found ? shared : apart);
	}
	Require(shared > 100 && apart > 100, "the cases are one-sided");

	const std::array<float, 3> eye{};
	Require(ShareAPixel({ { 1000, 0, 0 }, 100 }, { { 3000, 0, 0 }, 10 }, eye), "one behind the other");
	Require(!ShareAPixel({ { 1000, 0, 0 }, 100 }, { { -1000, 0, 0 }, 100 }, eye), "one behind the eye");
	Require(!ShareAPixel({ { 1000, 0, 0 }, 100 }, { { 1000, 300, 0 }, 100 }, eye), "side by side");
	Require(ShareAPixel({ { 0, 0, 0 }, 100 }, { { -1000, 0, 0 }, 1 }, eye), "the eye inside a tile");
}
