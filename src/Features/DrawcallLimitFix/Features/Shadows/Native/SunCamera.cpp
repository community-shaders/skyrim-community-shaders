// Port of BSShadowDirectionalLight::UpdateCamera (AE 108496, SE 101499) and its helpers:
//   sun direction smoothing   AE 108497      SE 101500; the bDisableShadowJumps branch is SE 101501, inline in AE
//   cull plane fit            AE 108499      SE 101502
//   convex hull, split step   AE 76219, 76226  SE 74493, 74500
//   NiCamera::WorldPtToScreen AE 70639       SE 69269
//   NiPlane from 3 points     AE 70804       SE 69427
//   NiPlane from normal+point AE 70803       SE 69426
//   NiPoint3::Normalize       AE 18829       SE 13836
// The cascades' boxes are not the engine's (FitSun): it fits each to its slice's corners, so their texels change size and slide as the camera
// turns.

#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunCamera.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Utils/VersionedRelocation.h"

#include "Features/DrawcallLimitFix/Features/Shadows/Native/EngineCameras.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/ShadowCameras.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <limits>
#include <xmmintrin.h>

namespace DCLF::Features::Shadows::Native::SunCameraImpl
{
	using Descriptor = RE::BSShadowLight::ShadowmapDescriptor;
	using SunData = RE::BSShadowDirectionalLight::RUNTIME_DATA;

	// Raw offsets with no CommonLib member, the same on SE and AE.
	constexpr std::size_t kNiAVObjectFlags = 0xF4;  // NiAVObject flags: bit 0 hides the light, and UpdateCamera then does nothing
	constexpr std::size_t kLightPending = 0xD0;     // BSLight::unk0D0, cleared at the end
	constexpr std::uint32_t kEngineCascades = 3;    // the light's split arrays hold 3; the engine does not check

	// The engine's constants, by their ids.
	constexpr float kMovedDistance = 0.01f;   // AE 187068, SE 229975
	constexpr float kEpsilon = 1e-6f;         // AE 187051, SE 229955
	constexpr float kBackOff = 15000.0f;      // AE 255468, SE 305896: shadow cameras sit this far back along the sun; their far plane
	constexpr float kDepthPad = 20.0f;        // AE 187406, SE 230691: units past the slice's depth range
	constexpr float kOrthoNear = 10.0f;       // AE 470027, SE 232794
	constexpr float kProjectEpsilon = 1e-5f;  // AE 190314, SE 235554
	constexpr float kMinFirstSlice = 500.0f;  // AE 189819, SE 234437
	constexpr float kHalf = 0.5f;             // AE 187405, SE 230690
	constexpr float kTwo = 2.0f;              // AE 186632, SE 228898

	constexpr std::array<float, 4> kUnitPort{ 0.0f, 1.0f, 1.0f, 0.0f };

	/** @brief The engine globals UpdateCamera reads. Ids are (SE, AE), or (SE, AE, AE 1.7) where 1.7 renumbered one. */
	struct EngineData
	{
		const float* viewShadowDistance;         // runtime clamp of the view's far distance (AE 415263, SE 528314)
		const std::uint8_t* disableShadowJumps;  // bDisableShadowJumps:Display
		const float* sunStaticTimeUpdateScale;   // fSunStaticTimeUpdateScale:Display
		const RE::NiPoint3* sunUp;               // (0, 1, 0), the up reference of the sun's basis (AE 388555, SE 511963)
		const std::uint32_t* resolution;         // the cascades' shadow map size (AE 411474, SE 524993)
		const float* shadowDistance;             // fShadowDistance:Display
		const float* firstSliceDistance;         // fFirstSliceDistance:Display
		const float* splitOverlap;               // fSplitOverlap:Display
		const float* jumpCos;                    // cosine of the jump angle, set by the light's constructor (AE 391871, SE 513810)
		const float* sunShadowUpdateTime;        // fSunShadowUpdateTime:Display
	};

	template <class T>
	T Resolve(REL::RelocationID a_id)
	{
		return reinterpret_cast<T>(a_id.address());
	}

	const EngineData& Data()
	{
		static const EngineData data{
			Resolve<const float*>(REL::RelocationID(528314, 415263)),
			Resolve<const std::uint8_t*>(REL::RelocationID(513807, 391866)),
			Resolve<const float*>(REL::RelocationID(513801, 391857)),
			Resolve<const RE::NiPoint3*>(REL::RelocationID(511963, 388555)),
			reinterpret_cast<const std::uint32_t*>(Util::VersionedRelocation::ResolveID(524993, 411474, 564435)),
			Resolve<const float*>(REL::RelocationID(513793, 391845)),
			Resolve<const float*>(REL::RelocationID(513795, 391848)),
			Resolve<const float*>(REL::RelocationID(513805, 391863)),
			Resolve<const float*>(REL::RelocationID(513810, 391871)),
			Resolve<const float*>(REL::RelocationID(513799, 391854)),
		};
		return data;
	}

	/** @brief The frame's real delta time: BSShaderManager::State timerValues[3] (AE 390956, SE 513216). */
	float RealDelta()
	{
		return CS_ENGINE_READ(ShaderManagerState, RE::BSShaderManager::State::GetSingleton()).timerValues[RE::BSShaderManager::kRealDelta];
	}

	/** @brief cvttss2si: truncation, 0x80000000 when out of range. */
	std::int32_t Trunc(float a_value)
	{
		return _mm_cvtt_ss2si(_mm_set_ss(a_value));
	}

	/** @brief The engine's ceil: truncate, then step up when positive with a fraction. Out of range values pass through. */
	float Ceil(float a_value)
	{
		const std::int32_t i = Trunc(a_value);
		if (i == std::numeric_limits<std::int32_t>::min() || static_cast<float>(i) == a_value)
			return a_value;
		return static_cast<float>(i + (std::signbit(a_value) ? 0 : 1));
	}

	RE::NiPoint3 Normalized(const RE::NiPoint3& a_point)
	{
		const float length = std::sqrt((a_point.x * a_point.x + a_point.y * a_point.y) + a_point.z * a_point.z);
		return length > kEpsilon ? a_point * (1.0f / length) : RE::NiPoint3{};
	}

	RE::NiFrustum MakeFrustum(float a_left, float a_right, float a_top, float a_bottom, float a_near, float a_far)
	{
		RE::NiFrustum frustum{};
		frustum.fLeft = a_left;
		frustum.fRight = a_right;
		frustum.fTop = a_top;
		frustum.fBottom = a_bottom;
		frustum.fNear = a_near;
		frustum.fFar = a_far;
		frustum.bOrtho = true;
		return frustum;
	}

	/** @brief NiRect's members are protected in CommonLib. a_values is left, right, top, bottom, as the engine lays them out. */
	template <class T>
	void SetRect(RE::NiRect<T>& a_rect, const std::array<T, 4>& a_values)
	{
		static_assert(sizeof(a_values) == sizeof(RE::NiRect<T>));
		std::memcpy(&a_rect, a_values.data(), sizeof(a_values));
	}

	/** @brief NiPlane from a normal and a point on it (AE 70803). */
	RE::NiPlane PlaneAt(const RE::NiPoint3& a_normal, const RE::NiPoint3& a_point)
	{
		RE::NiPlane plane{};
		plane.normal = a_normal;
		plane.constant = (a_point.y * a_normal.y + a_normal.x * a_point.x) + a_point.z * a_normal.z;
		return plane;
	}

	/** @brief NiPlane through three points (AE 70804): normal (p2 - p1) x (p3 - p2) normalized, through p1. */
	RE::NiPlane PlaneThrough(const RE::NiPoint3& a_p1, const RE::NiPoint3& a_p2, const RE::NiPoint3& a_p3)
	{
		return PlaneAt(Normalized((a_p2 - a_p1).Cross(a_p3 - a_p2)), a_p1);
	}

	// The 2D convex hull of the projected corners (AE 76219, AE 76226): a quickhull on integer points.
	constexpr std::uint32_t kHullPoints = 8;

	struct HullPoint
	{
		std::int32_t x;
		std::int32_t y;
	};

	struct HullNode
	{
		std::uint32_t point;
		std::uint32_t next;
	};

	struct HullLine
	{
		float nx;
		float ny;
		float d;
	};

	struct HullState
	{
		const HullPoint* points;
		std::array<HullNode, kHullPoints> nodes;
		std::uint32_t nodeCount;
	};

	HullLine LineThrough(const HullPoint& a_from, const HullPoint& a_to)
	{
		HullLine line{};
		line.nx = static_cast<float>(a_from.y) - static_cast<float>(a_to.y);
		line.ny = static_cast<float>(a_to.x) - static_cast<float>(a_from.x);
		line.d = static_cast<float>(a_from.x) * line.nx + line.ny * static_cast<float>(a_from.y);
		return line;
	}

	float LineSide(const HullLine& a_line, const HullPoint& a_point)
	{
		return (static_cast<float>(a_point.x) * a_line.nx + static_cast<float>(a_point.y) * a_line.ny) - a_line.d;
	}

	/** @brief AE 76226: adds the candidate farthest from a_line between two nodes, then splits the rest. */
	void HullSplit(HullState& a_state, std::uint32_t a_from, std::uint32_t a_to, const HullLine& a_line, std::uint32_t a_count, const std::uint32_t* a_candidates)
	{
		const HullPoint* points = a_state.points;
		std::uint32_t best = 0;
		float bestDistance = std::fabs(LineSide(a_line, points[a_candidates[0]]));
		for (std::uint32_t k = 1; k < a_count; ++k) {
			const float distance = std::fabs(LineSide(a_line, points[a_candidates[k]]));
			if (distance > bestDistance) {
				best = k;
				bestDistance = distance;
			}
		}
		const std::uint32_t added = a_state.nodeCount++;
		a_state.nodes[added].point = a_candidates[best];
		a_state.nodes[added].next = a_to;
		a_state.nodes[a_from].next = added;
		if (a_count <= 1)
			return;

		const HullPoint& peak = points[a_candidates[best]];
		const HullLine first = LineThrough(points[a_state.nodes[a_from].point], peak);
		const HullLine second = LineThrough(peak, points[a_state.nodes[a_to].point]);
		std::array<std::uint32_t, kHullPoints> firstSet{};
		std::array<std::uint32_t, kHullPoints> secondSet{};
		std::uint32_t firstCount = 0;
		std::uint32_t secondCount = 0;
		for (std::uint32_t k = 0; k < a_count; ++k) {
			if (k == best)
				continue;
			const std::uint32_t index = a_candidates[k];
			if (LineSide(first, points[index]) <= 0.0f) {
				if (0.0f < LineSide(second, points[index]))
					secondSet[secondCount++] = index;
			} else {
				firstSet[firstCount++] = index;
			}
		}
		if (firstCount != 0)
			HullSplit(a_state, a_from, added, first, firstCount, firstSet.data());
		if (secondCount != 0)
			HullSplit(a_state, added, a_to, second, secondCount, secondSet.data());
	}

	/** @brief AE 76219 for the 8 corners: writes the hull's point indices in order and returns their count. */
	std::uint32_t ConvexHull(const std::array<HullPoint, kHullPoints>& a_points, std::array<std::uint32_t, kHullPoints>& a_out)
	{
		HullState state{};
		state.points = a_points.data();
		state.nodes[0].point = 0;
		state.nodes[1].point = 0;
		for (std::uint32_t i = 1; i < kHullPoints; ++i) {
			const std::int32_t x = a_points[i].x;
			if (x < a_points[state.nodes[0].point].x)
				state.nodes[0].point = i;
			if (a_points[state.nodes[1].point].x < x)
				state.nodes[1].point = i;
		}
		state.nodes[0].next = 1;
		state.nodes[1].next = 0;
		state.nodeCount = 2;

		const HullLine line = LineThrough(a_points[state.nodes[0].point], a_points[state.nodes[1].point]);
		std::array<std::uint32_t, kHullPoints> upper{};
		std::array<std::uint32_t, kHullPoints> lower{};
		std::uint32_t upperCount = 0;
		std::uint32_t lowerCount = 0;
		for (std::uint32_t i = 0; i < kHullPoints; ++i) {
			if (i == state.nodes[0].point || i == state.nodes[1].point)
				continue;
			const float side = LineSide(line, a_points[i]);
			if (side <= 0.0f) {
				if (side < 0.0f)
					lower[lowerCount++] = i;
			} else {
				upper[upperCount++] = i;
			}
		}
		if (upperCount != 0)
			HullSplit(state, 0, 1, line, upperCount, upper.data());
		if (lowerCount != 0)
			HullSplit(state, 1, 0, line, lowerCount, lower.data());

		std::uint32_t count = 0;
		a_out[count++] = state.nodes[0].point;
		for (std::uint32_t node = state.nodes[0].next; node != 0 && count < kHullPoints; node = state.nodes[node].next)
			a_out[count++] = state.nodes[node].point;
		return count;
	}

	/** @brief The first 0x68 bytes of NiFrustumPlanes: what the engine builds and copies (unk68 and unk6C come from its stack). */
	struct PlaneSet
	{
		std::array<RE::NiPlane, 6> planes{};
		std::uint32_t active = 0;
		std::uint32_t base = 0x3F;
	};
	static_assert(sizeof(PlaneSet) == 0x68);
	static_assert(offsetof(RE::NiFrustumPlanes, activePlanes) == offsetof(PlaneSet, active));
	static_assert(offsetof(RE::NiFrustumPlanes, basePlaneStates) == offsetof(PlaneSet, base));

	void WriteCustomPlanes(RE::NiCullingProcess& a_process, const DCLF::ShadowCameras::Planes& a_planes)
	{
		PlaneSet set;
		for (std::uint32_t p = 0; p < 6; ++p)
			set.planes[p] = { { a_planes.plane[p][0], a_planes.plane[p][1], a_planes.plane[p][2] }, a_planes.plane[p][3] };
		set.active = a_planes.mask;
		std::memcpy(&a_process.customCullPlanes, &set, sizeof(PlaneSet));
		a_process.doCustomCullPlanes = true;
	}

	DCLF::ShadowCameras::Planes ToPlanes(const PlaneSet& a_set)
	{
		DCLF::ShadowCameras::Planes out;
		for (std::uint32_t p = 0; p < 6; ++p)
			out.plane[p] = { a_set.planes[p].normal.x, a_set.planes[p].normal.y, a_set.planes[p].normal.z, a_set.planes[p].constant };
		out.mask = a_set.active & 0x3Fu;
		return out;
	}

	/** @brief The farthest screen point along the sun, as the engine picks it (the last strictly greater). */
	std::uint32_t Farthest(const std::array<RE::NiPoint3, kHullPoints>& a_screen)
	{
		std::uint32_t farthest = 0;
		float maxZ = -FLT_MAX;
		for (std::uint32_t k = 0; k < kHullPoints; ++k) {
			if (a_screen[k].z > maxZ) {
				maxZ = a_screen[k].z;
				farthest = k;
			}
		}
		return farthest;
	}

	/**
	 * @brief AE 108499: side planes along the 5 longest edges of the projected corners' hull, each parallel to the sun, then a plane facing
	 * the sun through the farthest corner. a_corners are offsets from a_origin, projected to a_screen and a_points.
	 */
	PlaneSet FitCullPlanes(const std::array<RE::NiPoint3, kHullPoints>& a_corners, const std::array<RE::NiPoint3, kHullPoints>& a_screen,
		const std::array<HullPoint, kHullPoints>& a_points, const RE::NiPoint3& a_sun, const RE::NiPoint3& a_origin)
	{
		std::array<std::uint32_t, kHullPoints> hull{};
		const std::uint32_t count = ConvexHull(a_points, hull);
		PlaneSet set;
		std::array<float, 5> lengths{};
		std::uint32_t shortest = 0;
		std::uint32_t i = 0;
		for (; i < count; ++i) {
			const RE::NiPoint3& a = a_corners[hull[i]];
			const RE::NiPoint3& b = a_corners[hull[(i + 1) % count]];
			const float dx = a.x - b.x;
			const float dy = a.y - b.y;
			const float dz = a.z - b.z;
			const float length = std::sqrt((dy * dy + dx * dx) + dz * dz);
			std::uint32_t slot = i;
			if (i > 4 && length > lengths[shortest]) {
				slot = shortest;
				lengths[shortest] = length;
				shortest = 0;
				for (std::uint32_t j = 1; j < i && j < 5; ++j) {
					if (lengths[j] < lengths[shortest])
						shortest = j;
				}
			}
			if (slot >= 5)
				continue;
			lengths[slot] = length;
			if (length < lengths[shortest])
				shortest = slot;
			const RE::NiPoint3 p1 = a_origin + a;
			set.planes[slot] = PlaneThrough(p1, a_origin + b, p1 - a_sun);
			set.active |= 1u << slot;
		}
		const std::uint32_t last = i < 5 ? i : 5;
		set.planes[last] = PlaneAt(-a_sun, a_corners[Farthest(a_screen)] + a_origin);
		set.active |= 1u << last;
		return set;
	}

	/** @brief AE 108497: eases the sun direction toward the light's over fSunShadowUpdateTime and snaps on big jumps. */
	void SmoothSunDirection(SunData& a_sun, RE::NiPoint3& a_direction, std::uint32_t a_oldMode, const EngineData& a_data)
	{
		if (!(1.0f > a_sun.sunUpdate)) {
			if (a_sun.sunUpdateMode == 1) {
				a_sun.lastSunVector = a_sun.sunVector;
				a_sun.sunVector = a_direction;
				if (a_oldMode == 0)
					a_sun.sunUpdate = 0.0f;
			} else {
				const RE::NiPoint3& current = a_sun.sunVector;
				const float dot = (current.y * a_direction.y + current.x * a_direction.x) + current.z * a_direction.z;
				const float threshold = *a_data.jumpCos;
				if (dot < threshold) {
					const bool snaps = dot < 1.0f - ((1.0f - threshold) + (1.0f - threshold));
					a_sun.lastSunVector = snaps ? a_direction : a_sun.sunVector;
					a_sun.sunVector = a_direction;
					a_sun.sunUpdate = snaps ? 1.0f : 0.0f;
				} else {
					a_direction = a_sun.sunVector;
				}
			}
		}

		if (a_sun.sunUpdate < 1.0f) {
			const float time = *a_data.sunShadowUpdateTime;
			float t = RealDelta() / (time > kEpsilon ? time : kEpsilon) + a_sun.sunUpdate;
			t = t < 1.0f ? t : 1.0f;
			a_sun.sunUpdate = t;
			const RE::NiPoint3 source = a_sun.sunUpdateMode == 1 ? a_direction : a_sun.sunVector;
			a_direction = Normalized((source - a_sun.lastSunVector) * t + a_sun.lastSunVector);
			if (!(1.0f > a_sun.sunUpdate))
				a_sun.lastSunVector = a_sun.sunVector;
		}
	}

	/** @brief The view frustum's 4 corners at a_distance, as offsets from the camera: (+right +up), (-right +up), (+right -up), (-right -up). */
	void FrustumCorners(RE::NiPoint3* a_out, const RE::NiPoint3& a_dir, const RE::NiPoint3& a_up, const RE::NiPoint3& a_right, float a_distance)
	{
		const RE::NiPoint3 d = a_dir * a_distance;
		const RE::NiPoint3 u = a_up * a_distance;
		const RE::NiPoint3 r = a_right * a_distance;
		a_out[0] = (r + u) + d;
		a_out[1] = (-r + u) + d;
		a_out[2] = (r - u) + d;
		a_out[3] = (-r - u) + d;
	}

	/**
	 * @brief The view of a shadow camera at a_eye whose box is one unit wide and high, as the engine sets it to project a slice's corners:
	 * x and y come out in units.
	 */
	Snapshot::CameraView UnitView(const RE::NiMatrix3& a_basis, const RE::NiPoint3& a_eye, const Sun::SunInputs::NearLimits& a_limits)
	{
		Snapshot::CameraView view;
		view.position = a_eye;
		view.rotation = a_basis;
		view.frustum = MakeFrustum(0.0f, 1.0f, 1.0f, 0.0f, kOrthoNear, kBackOff);
		EngineCameras::KeepNear(view.frustum, a_limits.minNear, a_limits.maxFarNearRatio);
		SetRect(view.port, kUnitPort);
		Snapshot::FrameCamera::UpdateWorldToCam(view);
		return view;
	}

	/** @brief Projects origin + each corner. A failed projection keeps that slot's last value, as the engine's does. */
	void ProjectCorners(const Snapshot::CameraView& a_view, const RE::NiPoint3& a_origin, const std::array<RE::NiPoint3, kHullPoints>& a_corners,
		std::array<RE::NiPoint3, kHullPoints>& a_screen, std::array<HullPoint, kHullPoints>& a_points)
	{
		for (std::uint32_t k = 0; k < kHullPoints; ++k) {
			Snapshot::FrameCamera::WorldToScreen(a_view, a_origin + a_corners[k], a_screen[k], kProjectEpsilon);
			a_points[k] = { Trunc(Ceil(a_screen[k].x)), Trunc(Ceil(a_screen[k].y)) };
		}
	}

	/** @brief The view camera's axes as UpdateCamera takes them: up and right scaled to the frustum's edges at distance 1. */
	struct ViewAxes
	{
		RE::NiPoint3 dir, up, right;
		float nearDistance = 0.0f;
		float distance = 0.0f;  // the shadow distance: the view's far clamped
	};

	ViewAxes AxesOf(const RE::NiMatrix3& a_rotation, const RE::NiFrustum& a_view, float a_viewClamp)
	{
		const auto& r = a_rotation.entry;
		ViewAxes axes;
		axes.distance = a_viewClamp < a_view.fFar ? a_viewClamp : a_view.fFar;
		axes.nearDistance = a_view.fNear;
		axes.dir = { r[0][0], r[1][0], r[2][0] };
		axes.up = { r[0][1], r[1][1], r[2][1] };
		axes.right = { r[0][2], r[1][2], r[2][2] };
		if (!a_view.bOrtho) {
			axes.up = axes.up * a_view.fTop;
			axes.right = axes.right * a_view.fRight;
		}
		return axes;
	}

	/** @brief The square a sun cascade draws, in the shadow cameras' axes: right, up and along the sun. */
	struct Square
	{
		float right = 0.0f, up = 0.0f;  // the centre
		float half = 0.0f;
	};

	/**
	 * @brief The square around the bounding sphere of the view slice from a_near to a_far. A turning camera keeps the sphere's radius, so the
	 * texels keep their size, and the centre moves by whole texels, so each keeps its ground.
	 */
	Square SquareAround(const ViewAxes& a_axes, const RE::NiPoint3& a_position, const RE::NiMatrix3& a_basis, float a_near, float a_far, float a_resolution)
	{
		// The centre is as far from the near corners as from the far ones, or on the far plane if that lies beyond it.
		const float k = a_axes.up.Dot(a_axes.up) + a_axes.right.Dot(a_axes.right);
		const float distance = (std::min)(kHalf * (a_near + a_far) * (1.0f + k), a_far);
		const float radius = std::sqrt((a_far - distance) * (a_far - distance) + a_far * a_far * k);
		// A texel of border on each side: half for the snap, half for filtering at the edge.
		Square square{ .half = radius * a_resolution / (a_resolution - kTwo) };
		const float texel = kTwo * square.half / a_resolution;
		const RE::NiPoint3 centre = a_position + a_axes.dir * distance;
		const auto along = [&](std::uint32_t a_column) {
			const RE::NiPoint3 axis{ a_basis.entry[0][a_column], a_basis.entry[1][a_column], a_basis.entry[2][a_column] };
			return std::round(centre.Dot(axis) / texel) * texel;
		};
		square.right = along(2);
		square.up = along(1);
		return square;
	}

	/** @brief The square's sides and a_far along the sun. No plane toward the sun, because the casters there are flattened into the map. */
	DCLF::ShadowCameras::Planes SquarePlanes(const Square& a_square, const RE::NiMatrix3& a_basis, float a_far)
	{
		DCLF::ShadowCameras::Planes planes;
		std::uint32_t count = 0;
		const auto keep = [&](std::uint32_t a_column, float a_sign, float a_offset) {
			planes.plane[count] = { a_basis.entry[0][a_column] * a_sign, a_basis.entry[1][a_column] * a_sign, a_basis.entry[2][a_column] * a_sign, a_offset * a_sign };
			planes.mask |= 1u << count++;
		};
		keep(2, 1.0f, a_square.right - a_square.half);
		keep(2, -1.0f, a_square.right + a_square.half);
		keep(1, 1.0f, a_square.up - a_square.half);
		keep(1, -1.0f, a_square.up + a_square.half);
		keep(0, -1.0f, a_far);
		return planes;
	}
}

namespace DCLF::Features::Shadows::Native
{
	Sun::SunFrame FitSun(const Sun::SunInputs& a_inputs, const Snapshot::CameraView& a_view)
	{
		using namespace SunCameraImpl;
		Sun::SunFrame out;
		out.inputs = a_inputs;
		out.count = a_inputs.count;
		out.valid = a_inputs.count != 0;

		const RE::NiPoint3& viewPos = a_view.position;
		const ViewAxes axes = AxesOf(a_view.rotation, a_view.frustum, a_inputs.viewShadowDistance);
		const RE::NiMatrix3& basis = a_inputs.basis;
		const RE::NiPoint3 sunDir{ basis.entry[0][0], basis.entry[1][0], basis.entry[2][0] };
		std::array<RE::NiPoint3, kHullPoints> corners{};  // of a slice, as offsets from the camera: 4 at one end, then 4 at the other
		{
			FrustumCorners(corners.data(), axes.dir, axes.up, axes.right, axes.distance);
			FrustumCorners(corners.data() + 4, axes.dir, axes.up, axes.right, axes.nearDistance);
			std::array<HullPoint, kHullPoints> points{};
			std::array<RE::NiPoint3, kHullPoints> screen{};
			ProjectCorners(UnitView(basis, viewPos - sunDir * kBackOff, a_inputs.fullNear), viewPos, corners, screen, points);
			out.fullFrustum = ToPlanes(FitCullPlanes(corners, screen, points, sunDir, viewPos));
		}

		// The cameras' place along the sun, in whole units as the engine's.
		const float eye = std::floor(viewPos.Dot(sunDir)) - kBackOff;
		const auto resolution = static_cast<std::int32_t>(a_inputs.resolution);
		for (std::uint32_t i = 0; i < a_inputs.count; ++i) {
			FrustumCorners(corners.data(), axes.dir, axes.up, axes.right, a_inputs.start[i]);
			FrustumCorners(corners.data() + 4, axes.dir, axes.up, axes.right, a_inputs.end[i]);
			float nearest = FLT_MAX, farthest = -FLT_MAX;
			for (const auto& corner : corners) {
				const float depth = (viewPos + corner).Dot(sunDir) - eye;
				nearest = (std::min)(nearest, depth);
				farthest = (std::max)(farthest, depth);
			}
			const Square square = SquareAround(axes, viewPos, basis, a_inputs.start[i], a_inputs.end[i], static_cast<float>(resolution));

			auto& frustum = out.frustums[i];
			frustum = MakeFrustum(-square.half, square.half, square.half, -square.half, nearest - kDepthPad, farthest + kDepthPad);
			EngineCameras::KeepNear(frustum, a_inputs.cascadeNear[i].minNear, a_inputs.cascadeNear[i].maxFarNearRatio);
			RE::NiTransform world;
			world.rotate = basis;
			world.translate = basis * RE::NiPoint3{ eye, square.up, square.right };
			world.scale = 1.0f;

			auto& camera = out.cascades[i];
			DCLF::ShadowCameras::CameraMatrices(world, frustum, kUnitPort, camera);
			DCLF::ShadowCameras::FrustumPlanes(frustum, world, camera.frustum);
			camera.caster = camera.cull = SquarePlanes(square, basis, eye + frustum.fFar);
			camera.valid = true;
			out.transforms[i] = DCLF::ShadowCameras::LightTransform(world, frustum, { 0, resolution, resolution, 0 }, false, a_inputs.resolution, a_inputs.resolution);
		}
		return out;
	}

	bool UpdateSunCamera(RE::BSShadowDirectionalLight& a_light, const RE::NiCamera& a_viewCamera, Sun::SunFrame& a_out)
	{
		using namespace SunCameraImpl;

		RE::NiLight* niLight = a_light.light.get();
		if (SceneRenderer::Engine::At<std::uint8_t>(niLight, kNiAVObjectFlags) & 1)
			return false;

		const EngineData& data = Data();
		SunData& sun = a_light.GetShadowDirectionalLightRuntimeData();
		Snapshot::CameraView view;
		view.position = a_viewCamera.world.translate;
		view.rotation = a_viewCamera.world.rotate;
		view.frustum = a_viewCamera.GetRuntimeData2().viewFrustum;

		// The sun direction: the light's world X axis, smoothed or snapped against the last one.
		const auto& lightRotate = niLight->world.rotate.entry;
		RE::NiPoint3 sunDir{ lightRotate[0][0], lightRotate[1][0], lightRotate[2][0] };
		sun.sunVector = Normalized(sun.sunVector);
		const std::uint32_t oldMode = sun.sunUpdateMode;
		const RE::NiPoint3 travel = view.position - a_viewCamera.previousWorld.translate;
		const bool moved = kMovedDistance < std::sqrt((travel.x * travel.x + travel.y * travel.y) + travel.z * travel.z);
		sun.sunUpdateMode = moved ? 1 : 0;
		if (*data.disableShadowJumps == 0) {
			SmoothSunDirection(sun, sunDir, oldMode, data);
		} else if (sun.sunUpdate > 1.0f || moved) {
			sunDir = Normalized(sunDir);
			sun.sunVector = sunDir;
			sun.sunUpdate = 0.0f;
		} else {
			const float scale = *data.sunStaticTimeUpdateScale;
			sun.sunUpdate = RealDelta() / (scale > kEpsilon ? scale : kEpsilon) + sun.sunUpdate;
			sunDir = sun.sunVector;
		}

		// The shadow cameras' basis: columns sun, lift and side.
		const RE::NiPoint3 side = -Normalized(data.sunUp->Cross(sunDir));
		const RE::NiPoint3 lift = -Normalized(sunDir.Cross(side));
		RE::NiMatrix3 basis;
		for (std::uint32_t r = 0; r < 3; ++r) {
			basis.entry[r][0] = sunDir[r];
			basis.entry[r][1] = lift[r];
			basis.entry[r][2] = side[r];
		}

		// The cascade splits: an even step between the first slice and the end, then each split averages it with a log split.
		const std::uint32_t count = a_light.shadowMapCount;
		const float shadowDistance = *data.shadowDistance;
		const float firstSliceSetting = *data.firstSliceDistance;
		const float firstSlice = firstSliceSetting > kMinFirstSlice ? firstSliceSetting : kMinFirstSlice;
		const float evenFirst = shadowDistance / static_cast<float>(count);
		std::array<float, kEngineCascades> splits{};
		splits[0] = (evenFirst < firstSlice ? evenFirst : firstSlice) / shadowDistance;
		auto& descriptors = a_light.GetRuntimeData().shadowmapDescriptors;
		const std::uint32_t cascades = (std::min)({ count, kEngineCascades, static_cast<std::uint32_t>(descriptors.size()) });
		if (count > 1) {
			const float step = 1.0f / static_cast<float>(count - 1);
			for (std::uint32_t i = 1; i < cascades; ++i)
				splits[i] = ((1.0f - splits[0]) * static_cast<float>(i)) * step + splits[0];
		}

		RE::NiCamera& full = *sun.fullFrustumCamera;
		const auto nearLimits = [](RE::NiCamera& a_camera) {
			const auto& camera = a_camera.GetRuntimeData2();
			return Sun::SunInputs::NearLimits{ camera.minNearPlaneDist, camera.maxFarNearRatio };
		};
		Sun::SunInputs inputs;
		inputs.count = cascades;
		inputs.basis = basis;
		inputs.viewShadowDistance = *data.viewShadowDistance;
		inputs.overlap = *data.splitOverlap;
		inputs.resolution = *data.resolution;
		inputs.fullNear = nearLimits(full);
		const ViewAxes axes = AxesOf(view.rotation, view.frustum, inputs.viewShadowDistance);
		const float ratio = axes.distance / axes.nearDistance;
		const float range = axes.distance - axes.nearDistance;
		float start = axes.nearDistance;
		for (std::uint32_t i = 0; i < cascades; ++i) {
			const float split = splits[i];
			const float power = std::pow(ratio, split);
			sun.startSplitDistances[i] = inputs.start[i] = start;
			sun.endSplitDistances[i] = inputs.end[i] = (((range * split) + axes.nearDistance) + power * axes.nearDistance) * kHalf + inputs.overlap;
			start = inputs.end[i] - inputs.overlap * kTwo;
			auto& camera = descriptors[i].camera;
			if (!camera) {
				const SceneRenderer::Engine::ScopedMemoryContext context(EngineCameras::kMemoryContext);
				camera.reset(EngineCameras::NewCamera());
			}
			inputs.cascadeNear[i] = nearLimits(*camera);
		}

		a_out = FitSun(inputs, view);

		// The fit in the engine's own fields.
		RE::NiUpdateData update{};
		full.local.translate = view.position - sunDir * kBackOff;
		full.local.rotate = basis;
		EngineCameras::SetViewFrustum(full, MakeFrustum(0.0f, 1.0f, 1.0f, 0.0f, kOrthoNear, kBackOff));
		SetRect(full.GetRuntimeData2().port, kUnitPort);
		full.Update(update);
		for (auto& process : sun.fullFrustumCullingProcessArray)
			WriteCustomPlanes(*process, a_out.fullFrustum);
		for (std::uint32_t i = 0; i < cascades; ++i) {
			Descriptor& desc = descriptors[i];
			const auto& cascade = a_out.cascades[i];
			// Clip planes at the split's start (facing away from the camera) and end (facing back).
			desc.clipPlanes.cullingPlanes[0] = PlaneAt(axes.dir, axes.dir * inputs.start[i] + view.position);
			desc.clipPlanes.cullingPlanes[1] = PlaneAt(-axes.dir, axes.dir * inputs.end[i] + view.position);
			WriteCustomPlanes(*desc.cullingProcess, cascade.caster);
			const auto size = static_cast<std::int32_t>(inputs.resolution);
			SetRect(desc.port, std::array{ 0, size, size, 0 });
			RE::NiCamera& cam = *desc.camera;
			cam.local.translate = { cascade.eye[0], cascade.eye[1], cascade.eye[2] };
			cam.local.rotate = basis;
			EngineCameras::SetViewFrustum(cam, a_out.frustums[i]);
			SetRect(cam.GetRuntimeData2().port, cascade.port);
			cam.Update(update);

			if (!desc.shaderAccumulator) {
				desc.shaderAccumulator.reset(EngineCameras::NewAccumulator());
				desc.shaderAccumulator->GetRuntimeData().renderMode = RE::BSShaderAccumulator::RENDER_MODE::kShadowMapClamped;
				auto& flags = desc.shaderAccumulator->GetRuntimeFlags();
				flags.drawDecals = false;
				flags.isShadowMapAccumulator = true;
			}
			desc.shaderAccumulator->GetRuntimeData().activeShadowSceneNode = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		}

		SceneRenderer::Engine::At<std::uint8_t>(&a_light, kLightPending) = 0;
		return true;
	}
}
