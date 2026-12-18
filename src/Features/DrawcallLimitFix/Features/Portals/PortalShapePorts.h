#pragma once

// The multibound shapes' tests the portal walk calls, as pure functions on the shape's bytes (AE 1.6.1170). The render-thread walk
// runs on a copy of the graph (PortalGraph.h) on any thread, so it calls no engine function. Each function names the engine
// function it ports and keeps its operand order, so results match bit for bit.

#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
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

	// The tolerance of the box contains-point tests (0x141ad2818).
	inline constexpr float kContainsTolerance = 0.01f;

	using Set = PortalModel::PlaneSet;

	/** @brief 0x140e09da0, BSMultiBoundAABB vfunc 0x2C: the point within the box, past each face by at most the tolerance. */
	inline bool AabbContains(const void* a_s, const float a_p[3])
	{
		return !((std::abs(a_p[0] - F(a_s, 0x1C)) - F(a_s, 0x2C)) > kContainsTolerance) && !((std::abs(a_p[1] - F(a_s, 0x20)) - F(a_s, 0x30)) > kContainsTolerance) &&
		       !((std::abs(a_p[2] - F(a_s, 0x24)) - F(a_s, 0x34)) > kContainsTolerance);
	}

	/** @brief 0x140e09b10, BSMultiBoundAABB vfunc 0x29: no active plane has every corner behind it. A flat box (no z extent) tests four. */
	inline bool AabbWithin(const void* a_s, const Set& a_set)
	{
		if (!a_set.mask)
			return true;
		const float hz = F(a_s, 0x34);
		const bool flat = !(hz < 0.0f || hz > 0.0f);
		const float cx = F(a_s, 0x1C), cy = F(a_s, 0x20), cz = F(a_s, 0x24), hx = F(a_s, 0x2C), hy = F(a_s, 0x30);
		const float x0 = cx + hx, x1 = cx - hx, y0 = cy + hy, y1 = cy - hy, z0 = cz + hz, z1 = cz - hz;
		const std::array<std::array<float, 3>, 8> c{ { { x0, y0, z0 }, { x0, y0, z1 }, { x0, y1, z0 }, { x0, y1, z1 }, { x1, y0, z0 }, { x1, y0, z1 }, { x1, y1, z0 },
			{ x1, y1, z1 } } };
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((a_set.mask >> p) & 1))
				continue;
			const auto& n = a_set.plane[p];
			bool any = false;
			for (std::uint32_t k = 0; k < 8 && !any; ++k) {
				if (flat && !(k & 1))
					continue;
				any = (((n[0] * c[k][0] + n[1] * c[k][1]) + c[k][2] * n[2]) - n[3]) >= 0.0f;
			}
			if (!any)
				return false;
		}
		return true;
	}

	/** @brief 0x140e09ca0, BSMultiBoundAABB vfunc 0x2A: the box wholly in front of every active plane. */
	inline bool AabbCompletelyWithin(const void* a_s, const Set& a_set)
	{
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((a_set.mask >> p) & 1))
				continue;
			const auto& n = a_set.plane[p];
			const float centre = ((n[1] * F(a_s, 0x20) + n[0] * F(a_s, 0x1C)) + n[2] * F(a_s, 0x24));
			const float extent = ((std::abs(n[1]) * F(a_s, 0x30) + std::abs(n[0]) * F(a_s, 0x2C)) + std::abs(n[2]) * F(a_s, 0x34));
			if (!(centre - extent >= n[3]))
				return false;
		}
		return true;
	}

	/** @brief 0x140e0a440: an oriented box's eight corners, from its centre and its axes (the rows' columns) times its half extents. */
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

	/** @brief 0x140e0b080, BSMultiBoundOBB vfunc 0x2C: the point's projection on each axis within the half extent, by the tolerance. */
	inline bool ObbContains(const void* a_s, const float a_p[3])
	{
		if (static_cast<const std::uint8_t*>(a_s)[0x64])
			return AabbContains(a_s, a_p);
		const float cx = F(a_s, 0x1C), cy = F(a_s, 0x20), cz = F(a_s, 0x24);
		const float c0 = (cy * F(a_s, 0x4C) + cx * F(a_s, 0x40)) + cz * F(a_s, 0x58);
		const float c1 = (cy * F(a_s, 0x50) + cx * F(a_s, 0x44)) + cz * F(a_s, 0x5C);
		const float c2 = (cy * F(a_s, 0x54) + cx * F(a_s, 0x48)) + cz * F(a_s, 0x60);
		const float p0 = (F(a_s, 0x4C) * a_p[1] + F(a_s, 0x40) * a_p[0]) + F(a_s, 0x58) * a_p[2];
		if ((std::abs(p0 - c0) - F(a_s, 0x2C)) > kContainsTolerance)
			return false;
		const float p1 = (a_p[1] * F(a_s, 0x50) + F(a_s, 0x44) * a_p[0]) + a_p[2] * F(a_s, 0x5C);
		if ((std::abs(p1 - c1) - F(a_s, 0x30)) > kContainsTolerance)
			return false;
		const float p2 = (a_p[0] * F(a_s, 0x48) + a_p[1] * F(a_s, 0x54)) + a_p[2] * F(a_s, 0x60);
		return !((std::abs(p2 - c2) - F(a_s, 0x34)) > kContainsTolerance);
	}

	/** @brief 0x140e0ae60, BSMultiBoundOBB vfunc 0x29: no active plane has every corner behind it. A flat box tests four corners. */
	inline bool ObbWithin(const void* a_s, const Set& a_set)
	{
		if (static_cast<const std::uint8_t*>(a_s)[0x64])
			return AabbWithin(a_s, a_set);
		const auto c = ObbCorners(a_s);
		std::uint32_t hzBits;
		std::memcpy(&hzBits, static_cast<const std::byte*>(a_s) + 0x34, sizeof(hzBits));
		const std::uint32_t first = hzBits == 0 ? 1u : 0u, step = hzBits == 0 ? 2u : 1u;
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((a_set.mask >> p) & 1))
				continue;
			const auto& n = a_set.plane[p];
			bool any = false;
			for (std::uint32_t k = first; k < 8 && !any; k += step)
				any = (((n[0] * c[k][0] + n[1] * c[k][1]) + c[k][2] * n[2]) - n[3]) >= 0.0f;
			if (!any)
				return false;
		}
		return true;
	}

	/** @brief 0x140e0afa0, BSMultiBoundOBB vfunc 0x2A: every corner in front of every active plane. */
	inline bool ObbCompletelyWithin(const void* a_s, const Set& a_set)
	{
		if (static_cast<const std::uint8_t*>(a_s)[0x64])
			return AabbCompletelyWithin(a_s, a_set);
		const auto c = ObbCorners(a_s);
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((a_set.mask >> p) & 1))
				continue;
			const auto& n = a_set.plane[p];
			for (const auto& k : c)
				if (!((((n[0] * k[0] + n[1] * k[1]) + n[2] * k[2]) - n[3]) >= 0.0f))
					return false;
		}
		return true;
	}

	/** @brief 0x140e203c0, BSMultiBoundSphere vfunc 0x2C: the point nearer the centre than the radius. */
	inline bool SphereContains(const void* a_s, const float a_p[3])
	{
		const float dz = a_p[2] - F(a_s, 0x20), dx = a_p[0] - F(a_s, 0x18), dy = a_p[1] - F(a_s, 0x1C);
		return !(std::sqrt((dy * dy + dx * dx) + dz * dz) >= F(a_s, 0x24));
	}

	/** @brief The sphere's distance to a plane, as 0x140e20250 and 0x140e202f0 sum it. */
	inline float SphereDistance(const void* a_s, const std::array<float, 4>& a_n)
	{
		return ((F(a_s, 0x1C) * a_n[1] + F(a_s, 0x18) * a_n[0]) + F(a_s, 0x20) * a_n[2]) - a_n[3];
	}

	/** @brief 0x140e20250, BSMultiBoundSphere vfunc 0x29: not wholly behind an active plane. */
	inline bool SphereWithin(const void* a_s, const Set& a_set)
	{
		const float r = F(a_s, 0x24);
		for (std::uint32_t p = 0; p < 6; ++p)
			if (((a_set.mask >> p) & 1) && !(SphereDistance(a_s, a_set.plane[p]) > -r))
				return false;
		return true;
	}

	/** @brief 0x140e202f0, BSMultiBoundSphere vfunc 0x2A: wholly in front of every active plane. */
	inline bool SphereCompletelyWithin(const void* a_s, const Set& a_set)
	{
		const float r = F(a_s, 0x24);
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((a_set.mask >> p) & 1))
				continue;
			const float d = SphereDistance(a_s, a_set.plane[p]);
			if (!(d > -r) || !(d >= r))
				return false;
		}
		return true;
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
