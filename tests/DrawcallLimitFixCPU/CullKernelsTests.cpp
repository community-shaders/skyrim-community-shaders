// The CPU cull's wide kernels against the scalar form, on every instruction set the CPU has. The spheres sit on the boundaries as often
// as beside them, since that is where a fused multiply or another order of the sums changes a verdict.
#include "Check.h"
#include "SceneRenderer/Render/Direct/CullSimd.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

using namespace SceneRenderer::Direct::Simd;

namespace
{
	constexpr float kInfinity = std::numeric_limits<float>::infinity();

	/** @brief a_value, or one of its two neighbours. */
	float Near(std::mt19937& a_random, float a_value)
	{
		const auto pick = a_random() % 3;
		return pick == 0 ? a_value : std::nextafter(a_value, pick == 1 ? kInfinity : -kInfinity);
	}

	/** @brief A unit normal and its constant. */
	void RandomPlane(std::mt19937& a_random, float a_range, float* a_out)
	{
		std::uniform_real_distribution<float> unit(-1.0f, 1.0f);
		float n[3], length;
		do {
			for (auto& c : n)
				c = unit(a_random);
			length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		} while (length < 0.1f);
		for (int c = 0; c < 3; ++c)
			a_out[c] = n[c] / length;
		a_out[3] = unit(a_random) * a_range;
	}

	void Parabolic(ParabolicFn a_kernel, const char* a_name)
	{
		std::mt19937 random(0x5048);
		std::uniform_real_distribution<float> value(-3000.0f, 3000.0f), radius(0.0f, 900.0f);
		std::uint32_t kept = 0, dropped = 0;
		for (std::uint32_t trial = 0; trial < 4000; ++trial) {
			const std::uint32_t count = random() % 70;  // most are not a multiple of the vector width
			const float sphere[4]{ value(random), value(random), value(random), radius(random) + 1.0f };
			float plane[4];
			RandomPlane(random, 3000.0f, plane);
			// Unaligned on purpose: the columns start one float in.
			std::vector<float> x(count + 1), y(count + 1), z(count + 1), r(count + 1);
			for (std::uint32_t i = 1; i <= count; ++i) {
				x[i] = value(random), y[i] = value(random), z[i] = value(random), r[i] = radius(random);
				const float dx = x[i] - sphere[0], dy = y[i] - sphere[1], dz = z[i] - sphere[2];
				const float reach = std::sqrt((dx * dx + dy * dy) + dz * dz) - sphere[3];
				const float side = ((y[i] * plane[1] + x[i] * plane[0]) + z[i] * plane[2]) - plane[3];
				switch (random() % 8) {
				case 0:
					r[i] = -1.0f;  // unknown: always kept
					break;
				case 1:
					r[i] = 0.0f;
					break;
				case 2:
				case 3:
					r[i] = std::abs(Near(random, reach));  // touches the light's sphere
					break;
				case 4:
				case 5:
					r[i] = std::abs(Near(random, side));  // touches the plane between the hemispheres
					break;
				default:
					break;
				}
			}
			std::vector<std::uint64_t> dead((count + 63) / 64 + 1);
			for (auto& word : dead)
				word = (std::uint64_t(random()) << 32 | random()) & (std::uint64_t(random()) << 32 | random());
			const Spheres spheres{ x.data() + 1, y.data() + 1, z.data() + 1, r.data() + 1 };
			for (std::uint32_t flags = 0; flags < 4; ++flags) {
				for (const std::uint64_t* mask : { static_cast<const std::uint64_t*>(nullptr), static_cast<const std::uint64_t*>(dead.data()) }) {
					std::vector<std::uint8_t> pass(count + 1, 0xCD);
					a_kernel(spheres, count, sphere, plane, flags, mask, pass.data());
					CHECK(pass[count] == 0xCD);
					for (std::uint32_t i = 0; i < count; ++i) {
						const bool out = mask && ((mask[i >> 6] >> (i & 63)) & 1u);
						const bool expected = !out && ParabolicKept(spheres.x[i], spheres.y[i], spheres.z[i], spheres.r[i], sphere, plane, flags);
						if (pass[i] != (expected ? 1u : 0u)) {
							std::printf("%s: trial %u, lane %u of %u, flags %u: %u, the scalar form says %u\n", a_name, trial, i, count, flags, pass[i], expected);
							std::exit(1);
						}
						++(expected ? kept : dropped);
					}
				}
			}
		}
		CHECK(kept > 1000 && dropped > 1000);
	}

	/** @brief PlaneChunksFn one bound at a time. */
	bool PlaneKept(const std::uint32_t* a_set, std::uint32_t a_kind, float a_x, float a_y, float a_z, float a_r)
	{
		std::uint32_t active;
		std::memcpy(&active, a_set + 24, 4);
		bool outside = false, notContained = false;
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((active >> p) & 1u))
				continue;
			float n[4];
			std::memcpy(n, a_set + p * 4, 16);
			const float d = ((n[1] * a_y + n[0] * a_x) + a_z * n[2]) - n[3];
			outside |= d <= -a_r;
			notContained |= d <= -a_r || d < a_r;
		}
		return a_kind == 7u ? !outside : notContained;
	}

	void Planes(PlaneChunksFn a_kernel, const char* a_name)
	{
		std::mt19937 random(0x504C);
		std::uniform_real_distribution<float> value(-3000.0f, 3000.0f), radius(0.0f, 900.0f);
		std::uint32_t kept = 0, dropped = 0;
		for (std::uint32_t trial = 0; trial < 4000; ++trial) {
			std::uint32_t set[28]{};
			for (std::uint32_t p = 0; p < 6; ++p) {
				float plane[4];
				RandomPlane(random, 1500.0f, plane);
				std::memcpy(set + p * 4, plane, 16);
			}
			set[24] = random() & 0x3Fu;  // which planes are active: none is a case too
			const std::uint32_t chunks = 1 + random() % 5;
			std::vector<float> x(chunks * 16), y(x.size()), z(x.size()), r(x.size());
			for (std::size_t i = 0; i < x.size(); ++i) {
				x[i] = value(random), y[i] = value(random), z[i] = value(random), r[i] = radius(random);
				if (random() % 2) {
					float n[4];
					std::memcpy(n, set + (random() % 6) * 4, 16);
					r[i] = std::abs(Near(random, ((n[1] * y[i] + n[0] * x[i]) + z[i] * n[2]) - n[3]));  // touches a plane
				}
			}
			std::vector<std::uint16_t> lanes(chunks);
			for (auto& chunk : lanes)
				chunk = random() % 4 ? static_cast<std::uint16_t>(random()) : 0u;
			for (const std::uint32_t kind : { 7u, 8u }) {
				std::vector<std::uint16_t> pass(chunks + 1, 0xCDCD);
				a_kernel(set, kind, x.data(), y.data(), z.data(), r.data(), lanes.data(), pass.data(), chunks);
				CHECK(pass[chunks] == 0xCDCD);
				for (std::uint32_t i = 0; i < chunks * 16; ++i) {
					const bool expected = ((lanes[i / 16] >> (i % 16)) & 1u) && PlaneKept(set, kind, x[i], y[i], z[i], r[i]);
					if (((pass[i / 16] >> (i % 16)) & 1u) != (expected ? 1u : 0u)) {
						std::printf("%s: trial %u, bound %u, kind %u, planes %02X: the scalar form says %u\n", a_name, trial, i, kind, set[24], expected);
						std::exit(1);
					}
					++(expected ? kept : dropped);
				}
			}
		}
		CHECK(kept > 1000 && dropped > 1000);
	}
}

int main()
{
	const auto level = org::cpu::Supported();
	struct Kernels
	{
		Level level;
		ParabolicFn parabolic;
		PlaneChunksFn planes;
	};
	const Kernels all[]{ { Level::Avx2, &ParabolicAvx2, &PlaneChunksAvx2 }, { Level::Avx512, &ParabolicAvx512, &PlaneChunksAvx512 } };
	for (const auto& kernels : all) {
		const char* name = org::cpu::NameOf(kernels.level);
		if (level < kernels.level) {
			std::printf("%s: not on this CPU, skipped\n", name);
			continue;
		}
		Parabolic(kernels.parabolic, name);
		Planes(kernels.planes, name);
		std::printf("%s: the paraboloid and plane kernels match the scalar form\n", name);
	}
}
