#pragma once

// Ports of the engine's camera, plane and viewport arithmetic, so DCLF can derive its own cameras.
// The ports follow the engine operation for operation so results match it to the bit. Do not "simplify" the math.
// Self-contained.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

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
	/** @brief Six planes as normal and constant, plus the active mask. A sphere is outside when n.c - d < -r. */
	struct Planes
	{
		std::array<std::array<float, 4>, 6> plane{};
		std::uint32_t mask = 0;
	};

	/** @brief A camera with the matrices BSGraphics::State::SetCameraData (0x140e56d70) builds, plus its eye, port and cull planes. */
	struct Camera
	{
		// Row-major like the engine's camera data. VS_PerFrame holds the transposes.
		std::array<float, 16> view{}, proj{}, viewProj{};
		std::array<float, 3> eye{};   // posAdjust
		std::array<float, 4> port{};  // NiRect<float>: left, right, top, bottom, y up
		Planes frustum;
		Planes caster;                // UpdateCamera's caster volume. Mask 0 means none.
		Planes cull;                  // the caster volume if there is one, else the frustum
		// For a portal-strict light, its light context index + 1. Its casters must pass the strict gates. 0 means not gated.
		std::uint32_t portalContext = 0;
		// Point lights cull by sphere and hemisphere plane, not a frustum (BSParabolicCullingProcess, FUN_141519d20).
		// The back map skips casters wholly in front of the plane, per FUN_14151a1e0's codes 1 and 3.
		bool parabolic = false, parabolicBack = false, parabolicBothSides = false;
		std::array<float, 4> parabolicSphere{}, parabolicPlane{};  // centre and radius; normal and constant
		bool valid = false;
	};

	/** @brief NiCullingProcess::SetFrustum's planes, ported from FUN_140d32cc0. */
	void FrustumPlanes(const RE::NiFrustum& a_frustum, const RE::NiTransform& a_world, Planes& a_out);

	/** @brief Turns each side of a perspective frustum outwards by a_radians (each side's angle capped at about 86 degrees). */
	void WidenFrustum(RE::NiFrustum& a_frustum, float a_radians);

	/** @brief A camera's eye, then its far rectangle's corners, in the order FUN_14150aba0 (AE; SE FUN_14131e000) builds them. */
	using Corners = std::array<std::array<float, 3>, 5>;
	/** @brief The eye and far corners of a_camera's view frustum (Corners). */
	Corners FrustumCorners(const RE::NiCamera& a_camera);
	/** @brief The same for a view given by its frustum and world transform. */
	Corners FrustumCorners(const RE::NiFrustum& a_frustum, const RE::NiTransform& a_world);
	/** @brief Whether a corner is inside all six planes, or an edge between corners crosses into them. Tests all six, whatever the mask. */
	bool CornersOrEdgesInside(const Corners& a_points, const Planes& a_planes);
	/** @brief Port of FUN_14150aba0 (AE; SE FUN_14131e000): whether two cameras' view frusta intersect. */
	bool FrustaIntersect(const RE::NiCamera& a_view, const RE::NiCamera& a_light);
	/** @brief The same test with the view given by its frustum and world transform (the drawn camera, for example). */
	bool FrustaIntersect(const RE::NiFrustum& a_viewFrustum, const RE::NiTransform& a_viewWorld, const RE::NiCamera& a_light);
	/** @brief The same test with both views given by their frustum and world transform. */
	bool FrustaIntersect(const RE::NiFrustum& a_viewFrustum, const RE::NiTransform& a_viewWorld, const RE::NiFrustum& a_lightFrustum,
		const RE::NiTransform& a_lightWorld);
	/** @brief Port of BSMultiBoundSphere's plane test (AE 0x140e20250, SE FUN_140d48cc0) against the active planes. NaN counts as outside. */
	bool SphereInside(const float (&a_centre)[3], float a_radius, const Planes& a_planes);
	/**
	 * @brief The lodFade test of the shadow lights' UpdateCamera: whether a light at a_position with a_radius is past the lodFade cutoff
	 * from a_view. A frustum light sums the squared distance as (y + x) + z, a paraboloid as (x + y) + z: a_frustumOrder picks.
	 */
	bool LodFaded(const RE::NiCamera& a_view, const RE::NiPoint3& a_position, float a_radius, bool a_frustumOrder);
	/** @brief What BSCullingProcess::Process2 (0x140e28690) tests. The custom planes replace the frustum whole when present. */
	void CullPlanes(const RE::NiCullingProcess* a_process, const RE::NiCamera& a_camera, Planes& a_out);
	/** @brief SetCameraData's matrices and eye (FUN_140e57ae0), and the port. */
	void CameraMatrices(const RE::NiCamera& a_camera, Camera& a_out);
	/** @brief The same for a camera given by its world transform, frustum and port (left, right, top, bottom). */
	void CameraMatrices(const RE::NiTransform& a_world, const RE::NiFrustum& a_frustum, const std::array<float, 4>& a_port, Camera& a_out);
	/**
	 * @brief Writes VS_PerFrame (b12) with the camera matrices and CameraPosAdjust. Everything else is zero,
	 * since Utility.hlsl's shadow modes read only the view-projection and the eye.
	 */
	inline constexpr std::uint32_t kBlockBytes = 45 * 16;
	void Block(const Camera& a_camera, std::byte* a_out);
	/** @brief The engine's 4x4 multiply (FUN_1404a6ed0): a times b, row-major, each sum in its order. */
	std::array<float, 16> Multiply(const std::array<float, 16>& a_a, const std::array<float, 16>& a_b);
	/**
	 * @brief The light transform BSShadowLight::RenderShadowmap (AE 0x1414f0cf0, SE 0x141305610) writes into a descriptor after its draw:
	 * the camera's view with its translation, times its projection. An orthographic camera that is not a paraboloid's first grows its
	 * frustum from the descriptor's port (left, right, top, bottom texels) to the whole target, and maps into texture space.
	 */
	/**
	 * @brief The frustum RenderShadowmap hands SetCameraData after its draw: grown from the port to the whole target for an orthographic
	 * camera that is not a paraboloid's, and with top and bottom swapped. a_toTexture says whether it grew.
	 */
	RE::NiFrustum ShadowmapFrustum(const RE::NiCamera& a_camera, const std::array<std::int32_t, 4>& a_port, bool a_parabolic, std::uint32_t a_width,
		std::uint32_t a_height, bool& a_toTexture);
	/** @brief The same from a camera's frustum. */
	RE::NiFrustum ShadowmapFrustum(const RE::NiFrustum& a_frustum, const std::array<std::int32_t, 4>& a_port, bool a_parabolic, std::uint32_t a_width,
		std::uint32_t a_height, bool& a_toTexture);
	std::array<float, 16> LightTransform(const RE::NiCamera& a_camera, const std::array<std::int32_t, 4>& a_port, bool a_parabolic, std::uint32_t a_width,
		std::uint32_t a_height);
	/** @brief The same for a camera given by its world transform and frustum. */
	std::array<float, 16> LightTransform(const RE::NiTransform& a_world, const RE::NiFrustum& a_frustum, const std::array<std::int32_t, 4>& a_port, bool a_parabolic,
		std::uint32_t a_width, std::uint32_t a_height);
	/** @brief Renderer::UpdateViewPort's (0x140e441c0) viewport as x, y, width, height. */
	std::array<std::uint32_t, 4> Viewport(const std::array<float, 4>& a_port, std::uint32_t a_width, std::uint32_t a_height);

	/** @brief Equal bits, or within 1e-5 relative. Plane normalisation divides, so exact match is too strict. */
	bool Close(float a_a, float a_b);
	bool SamePlanes(const Planes& a_a, const Planes& a_b);
	/** @brief Describes the first difference between two plane sets, for logging. */
	std::string DescribePlanes(const Planes& a_mine, const Planes& a_engine);
}
