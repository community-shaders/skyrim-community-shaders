#pragma once

// The engine's camera, plane and viewport arithmetic. Each operation is in the engine's order, so results match to the bit. Do not "simplify" the math.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RE/N/NiFrustum.h"
#include "RE/N/NiPoint3.h"

namespace RE
{
	class BSShadowLight;
	class NiAVObject;
	class NiCamera;
	class NiTransform;
	class NiCullingProcess;
}

namespace DCLF::ShadowCameras
{
	/** @brief As normal and constant. A sphere is outside when n.c - d < -r. */
	struct Planes
	{
		std::array<std::array<float, 4>, 6> plane{};
		std::uint32_t mask = 0;
	};

	/** @brief The matrices BSGraphics::State::SetCameraData (AE 77503) builds. */
	struct Camera
	{
		// Row-major. VS_PerFrame holds the transposes.
		std::array<float, 16> view{}, proj{}, viewProj{};
		std::array<float, 3> eye{};   // posAdjust
		std::array<float, 4> port{};  // NiRect<float>: left, right, top, bottom, y up
		Planes frustum;
		Planes caster;  // UpdateCamera's caster volume. Mask 0 means none.
		Planes cull;    // the caster volume if there is one, else the frustum
		// For a portal-strict light, its light context index + 1: its casters must pass the strict gates.
		std::uint32_t portalContext = 0;
		// Point lights cull by sphere and hemisphere plane (BSParabolicCullingProcess, AE 108602). The back map skips casters wholly in front of the plane
		// (AE 108609's codes 1 and 3).
		bool parabolic = false, parabolicBack = false, parabolicBothSides = false;
		std::array<float, 4> parabolicSphere{}, parabolicPlane{};  // centre and radius; normal and constant
		bool valid = false;
	};

	/** @brief As NiCullingProcess::SetFrustum (AE 70808). */
	void FrustumPlanes(const RE::NiFrustum& a_frustum, const RE::NiTransform& a_world, Planes& a_out);

	/** @brief The engine's test of two cameras' view frusta (AE 108306, SE 101312). */
	bool FrustaIntersect(const RE::NiCamera& a_view, const RE::NiCamera& a_light);
	bool FrustaIntersect(const RE::NiFrustum& a_viewFrustum, const RE::NiTransform& a_viewWorld, const RE::NiFrustum& a_lightFrustum,
		const RE::NiTransform& a_lightWorld);
	/** @brief As BSMultiBoundSphere's test (AE 76396, SE 74665). NaN counts as outside. */
	bool SphereInside(const float (&a_centre)[3], float a_radius, const Planes& a_planes);
	/**
	 * @brief The shadow lights' UpdateCamera test: past the lodFade cutoff from a_view. A frustum light sums the squared distance as (y + x) + z
	 * (a_frustumOrder), a paraboloid as (x + y) + z.
	 */
	bool LodFaded(const RE::NiCamera& a_view, const RE::NiPoint3& a_position, float a_radius, bool a_frustumOrder);
	/** @brief As BSCullingProcess::Process2 (AE 76554): the custom planes when present, else the frustum. */
	void CullPlanes(const RE::NiCullingProcess* a_process, const RE::NiCamera& a_camera, Planes& a_out);
	/** @brief As SetCameraData (AE 77510). */
	void CameraMatrices(const RE::NiCamera& a_camera, Camera& a_out);
	/** @brief a_port is left, right, top, bottom. */
	void CameraMatrices(const RE::NiTransform& a_world, const RE::NiFrustum& a_frustum, const std::array<float, 4>& a_port, Camera& a_out);
	/** @brief VS_PerFrame (b12). Utility.hlsl's shadow modes read only the view-projection and the eye, so everything but the camera is zero. */
	inline constexpr std::uint32_t kBlockBytes = 45 * 16;
	void Block(const Camera& a_camera, std::byte* a_out);
	/** @brief The engine's 4x4 multiply (AE 30067), row-major. */
	std::array<float, 16> Multiply(const std::array<float, 16>& a_a, const std::array<float, 16>& a_b);
	/**
	 * @brief The transform RenderShadowmap (AE 107604, SE 100820) writes into a descriptor: the view with its translation, times the shadow
	 * map's projection. An orthographic view that is not a paraboloid's grows from the port to the whole target and goes on into texture space. a_port is left, right, top, bottom texels.
	 */
	std::array<float, 16> LightTransform(const RE::NiCamera& a_camera, const std::array<std::int32_t, 4>& a_port, bool a_parabolic, std::uint32_t a_width,
		std::uint32_t a_height);
	std::array<float, 16> LightTransform(const RE::NiTransform& a_world, const RE::NiFrustum& a_frustum, const std::array<std::int32_t, 4>& a_port, bool a_parabolic,
		std::uint32_t a_width, std::uint32_t a_height);
	/** @brief Renderer::UpdateViewPort's (AE 77240), as x, y, width, height. */
	std::array<std::uint32_t, 4> Viewport(const std::array<float, 4>& a_port, std::uint32_t a_width, std::uint32_t a_height);
}
