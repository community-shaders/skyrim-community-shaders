#pragma once

// DCLF draws the water reflection's cube map faces as a view of the one scene. The feature owns
// the engine hooks (ReflectionFaces) and the per-frame work (ReflectionView, ReflectionEpoch), and reaches what every bucketed view shares only
// through the view engine's calls.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>
#include <string>

namespace DCLF::ShadowCameras
{
	struct Camera;
}

namespace DCLF::Features::Reflection
{
	// Checked against Core's at install.
	inline constexpr std::uint8_t kSetReflection = 1u << 5;
	inline constexpr std::uint32_t kViewReflection = 1u << 7;
	inline constexpr std::uint32_t kFaces = 6;

	Api::Feature Feature();

	// After tree LOD's decision.
	void Prepare(const Api::ViewPointContext& a_context);
	bool Covered(const Api::ViewCoverage& a_coverage);
	// Hidden by TESWaterReflections::Update around the cube faces.
	void CullHiddenByUpdate(Api::CullHiddenNodes& a_nodes);
	/**
	 * @brief Render thread, for each face an update asks for. a_drawn: its sky was drawn or cleared, so its LOD is to follow. Without it the face
	 * keeps its last picture. a_lodRoots: ReflectionFaces::LodRoots.
	 */
	void FaceOriented(const ShadowCameras::Camera& a_camera, std::uint32_t a_face, std::uint32_t a_lodRoots, bool a_drawn);

	// Inside the depth commit.
	void Execute(const Api::ViewPointContext& a_context);
	std::string Report();
}
