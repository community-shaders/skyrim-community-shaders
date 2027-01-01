#pragma once

// The multibound shapes' tests as pure functions on the shape's bytes (AE 1.6.1170), because the render-thread walk runs on a copy of
// the graph and calls no engine function. Each keeps the engine's operand order, so that the results can match to the last bit on AE.

#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace DCLF::PortalShapes::Ports
{
	/** @brief The BSMultiBoundShape classes a room or an occlusion box can hold. */
	enum class Bound : std::uint8_t
	{
		None,
		AABB,    // BSMultiBoundAABB: centre +0x1C, half extents +0x2C
		OBB,     // BSMultiBoundOBB: centre +0x1C, half extents +0x2C, axes as rows at +0x40, axis-aligned flag +0x64
		Sphere,  // BSMultiBoundSphere: centre +0x18, radius +0x24
	};

	/** @brief The bytes of a shape a port reads. */
	inline constexpr std::size_t kBoundBytes = 0x68;

	inline float F(const void* a_shape, std::size_t a_offset)
	{
		float value;
		std::memcpy(&value, static_cast<const std::byte*>(a_shape) + a_offset, sizeof(value));
		return value;
	}

	// The tolerance of the box contains-point tests (AE 187068).
	inline constexpr float kContainsTolerance = 0.01f;

	using Set = PortalModel::PlaneSet;

	/** @brief Whether every active plane of a_set passes a_test. */
	template <class F>
	bool EveryPlane(const Set& a_set, F&& a_test)
	{
		for (std::uint32_t p = 0; p < 6; ++p)
			if (((a_set.mask >> p) & 1) && !a_test(a_set.plane[p]))
				return false;
		return true;
	}

	/** @brief The boxes' in-view test: no active plane has every corner behind it. A flat box tests its four odd corners. */
	inline bool CornersWithin(const std::array<std::array<float, 3>, 8>& a_corners, bool a_flat, const Set& a_set)
	{
		return EveryPlane(a_set, [&](const std::array<float, 4>& n) {
			for (std::size_t k = a_flat ? 1 : 0; k < 8; k += a_flat ? 2 : 1)
				if ((((n[0] * a_corners[k][0] + n[1] * a_corners[k][1]) + a_corners[k][2] * n[2]) - n[3]) >= 0.0f)
					return true;
			return false;
		});
	}

	/** @brief AE 75918, BSMultiBoundAABB vfunc 0x2C. */
	inline bool AabbContains(const void* a_s, const float a_p[3])
	{
		return !((std::abs(a_p[0] - F(a_s, 0x1C)) - F(a_s, 0x2C)) > kContainsTolerance) && !((std::abs(a_p[1] - F(a_s, 0x20)) - F(a_s, 0x30)) > kContainsTolerance) &&
		       !((std::abs(a_p[2] - F(a_s, 0x24)) - F(a_s, 0x34)) > kContainsTolerance);
	}

	/** @brief AE 75915, BSMultiBoundAABB vfunc 0x29. */
	inline bool AabbWithin(const void* a_s, const Set& a_set)
	{
		const float hz = F(a_s, 0x34);
		const bool flat = !(hz < 0.0f || hz > 0.0f);
		const float cx = F(a_s, 0x1C), cy = F(a_s, 0x20), cz = F(a_s, 0x24), hx = F(a_s, 0x2C), hy = F(a_s, 0x30);
		const float x0 = cx + hx, x1 = cx - hx, y0 = cy + hy, y1 = cy - hy, z0 = cz + hz, z1 = cz - hz;
		const std::array<std::array<float, 3>, 8> c{ { { x0, y0, z0 }, { x0, y0, z1 }, { x0, y1, z0 }, { x0, y1, z1 }, { x1, y0, z0 }, { x1, y0, z1 }, { x1, y1, z0 },
			{ x1, y1, z1 } } };
		return CornersWithin(c, flat, a_set);
	}

	/** @brief AE 75916, BSMultiBoundAABB vfunc 0x2A. */
	inline bool AabbCompletelyWithin(const void* a_s, const Set& a_set)
	{
		return EveryPlane(a_set, [&](const std::array<float, 4>& n) {
			const float centre = ((n[1] * F(a_s, 0x20) + n[0] * F(a_s, 0x1C)) + n[2] * F(a_s, 0x24));
			const float extent = ((std::abs(n[1]) * F(a_s, 0x30) + std::abs(n[0]) * F(a_s, 0x2C)) + std::abs(n[2]) * F(a_s, 0x34));
			return centre - extent >= n[3];
		});
	}

	/** @brief AE 75931: an oriented box's eight corners, from its centre and its axes (the rows' columns) times its half extents. */
	inline std::array<std::array<float, 3>, 8> ObbCorners(const void* a_s)
	{
		const float hx = F(a_s, 0x2C), hy = F(a_s, 0x30), hz = F(a_s, 0x34);
		const float c[3]{ F(a_s, 0x1C), F(a_s, 0x20), F(a_s, 0x24) };
		const float a[3]{ hx * F(a_s, 0x40), hx * F(a_s, 0x4C), hx * F(a_s, 0x58) };
		const float b[3]{ hy * F(a_s, 0x44), hy * F(a_s, 0x50), hy * F(a_s, 0x5C) };
		const float e[3]{ hz * F(a_s, 0x48), hz * F(a_s, 0x54), hz * F(a_s, 0x60) };
		std::array<std::array<float, 3>, 8> out{};
		for (std::uint32_t i = 0; i < 3; ++i) {
			const float plusA = a[i] + c[i], minusA = c[i] - a[i];
			const float sum = e[i] + b[i], difference = b[i] - e[i];
			out[0][i] = plusA + sum;
			out[1][i] = difference + plusA;
			out[2][i] = plusA - difference;
			out[3][i] = plusA - sum;
			out[4][i] = sum + minusA;
			out[5][i] = difference + minusA;
			out[6][i] = minusA - difference;
			out[7][i] = minusA - sum;
		}
		return out;
	}

	/** @brief AE 75936, BSMultiBoundOBB vfunc 0x2C. */
	inline bool ObbContains(const void* a_s, const float a_p[3])
	{
		if (static_cast<const std::uint8_t*>(a_s)[0x64])
			return AabbContains(a_s, a_p);
		const float cx = F(a_s, 0x1C), cy = F(a_s, 0x20), cz = F(a_s, 0x24);
		for (std::size_t i = 0; i < 3; ++i) {
			const float ax = F(a_s, 0x40 + 4 * i), ay = F(a_s, 0x4C + 4 * i), az = F(a_s, 0x58 + 4 * i);
			const float centre = (cy * ay + cx * ax) + cz * az;
			const float point = (ay * a_p[1] + ax * a_p[0]) + az * a_p[2];
			if ((std::abs(point - centre) - F(a_s, 0x2C + 4 * i)) > kContainsTolerance)
				return false;
		}
		return true;
	}

	/** @brief AE 75934, BSMultiBoundOBB vfunc 0x29. */
	inline bool ObbWithin(const void* a_s, const Set& a_set)
	{
		if (static_cast<const std::uint8_t*>(a_s)[0x64])
			return AabbWithin(a_s, a_set);
		// Flat by the extent's bits here, so -0 is not.
		return CornersWithin(ObbCorners(a_s), std::bit_cast<std::uint32_t>(F(a_s, 0x34)) == 0, a_set);
	}

	/** @brief AE 75935, BSMultiBoundOBB vfunc 0x2A. */
	inline bool ObbCompletelyWithin(const void* a_s, const Set& a_set)
	{
		if (static_cast<const std::uint8_t*>(a_s)[0x64])
			return AabbCompletelyWithin(a_s, a_set);
		const auto c = ObbCorners(a_s);
		return EveryPlane(a_set, [&](const std::array<float, 4>& n) {
			for (const auto& k : c)
				if (!((((n[0] * k[0] + n[1] * k[1]) + n[2] * k[2]) - n[3]) >= 0.0f))
					return false;
			return true;
		});
	}

	/** @brief AE 76399, BSMultiBoundSphere vfunc 0x2C. */
	inline bool SphereContains(const void* a_s, const float a_p[3])
	{
		const float dz = a_p[2] - F(a_s, 0x20), dx = a_p[0] - F(a_s, 0x18), dy = a_p[1] - F(a_s, 0x1C);
		return !(std::sqrt((dy * dy + dx * dx) + dz * dz) >= F(a_s, 0x24));
	}

	/** @brief The sphere's distance to a plane, as AE 76396 and AE 76397 sum it. */
	inline float SphereDistance(const void* a_s, const std::array<float, 4>& a_n)
	{
		return ((F(a_s, 0x1C) * a_n[1] + F(a_s, 0x18) * a_n[0]) + F(a_s, 0x20) * a_n[2]) - a_n[3];
	}

	/** @brief AE 76396, BSMultiBoundSphere vfunc 0x29. */
	inline bool SphereWithin(const void* a_s, const Set& a_set)
	{
		const float r = F(a_s, 0x24);
		return EveryPlane(a_set, [&](const std::array<float, 4>& n) { return SphereDistance(a_s, n) > -r; });
	}

	/** @brief AE 76397, BSMultiBoundSphere vfunc 0x2A. */
	inline bool SphereCompletelyWithin(const void* a_s, const Set& a_set)
	{
		const float r = F(a_s, 0x24);
		return EveryPlane(a_set, [&](const std::array<float, 4>& n) {
			const float d = SphereDistance(a_s, n);
			return d > -r && d >= r;
		});
	}

	/** @brief vfunc 0x2C by class. A shape of no known class holds nothing. */
	inline bool Contains(Bound a_kind, const void* a_s, const float a_p[3])
	{
		switch (a_kind) {
		case Bound::AABB:
			return AabbContains(a_s, a_p);
		case Bound::OBB:
			return ObbContains(a_s, a_p);
		case Bound::Sphere:
			return SphereContains(a_s, a_p);
		default:
			return false;
		}
	}

	/** @brief vfunc 0x29 by class. A shape of no known class is in view. */
	inline bool Within(Bound a_kind, const void* a_s, const Set& a_set)
	{
		switch (a_kind) {
		case Bound::AABB:
			return AabbWithin(a_s, a_set);
		case Bound::OBB:
			return ObbWithin(a_s, a_set);
		case Bound::Sphere:
			return SphereWithin(a_s, a_set);
		default:
			return true;
		}
	}

	/** @brief vfunc 0x2A by class. A shape of no known class is not wholly inside. */
	inline bool CompletelyWithin(Bound a_kind, const void* a_s, const Set& a_set)
	{
		switch (a_kind) {
		case Bound::AABB:
			return AabbCompletelyWithin(a_s, a_set);
		case Bound::OBB:
			return ObbCompletelyWithin(a_s, a_set);
		case Bound::Sphere:
			return SphereCompletelyWithin(a_s, a_set);
		default:
			return false;
		}
	}
}
