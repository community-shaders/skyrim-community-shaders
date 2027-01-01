#include "Features/DrawcallLimitFix/Features/OcclusionMaps/OcclusionMaps.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/Skylighting.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "Snapshot/PrecipitationOcclusion.h"

#include <cstring>

namespace DCLF::Features::OcclusionMaps
{
	using enum RE::BSShaderProperty::EShaderPropertyFlag;

	namespace
	{
		template <class... Flags>
		bool Any(const Api::OccluderLeaf& a_leaf, Flags... a_flags)
		{
			return (a_leaf.flags & (static_cast<std::uint64_t>(a_flags) | ...)) != 0;
		}

		std::uint32_t DepthTechnique(const Api::OccluderLeaf& a_leaf)
		{
			using enum RE::BSUtilityShader::Flags;
			stl::enumeration<RE::BSUtilityShader::Flags> technique;
			technique.set(RenderDepth);
			if (Any(a_leaf, kVertexColors))
				technique.set(Vc);
			if (a_leaf.alphaTesting) {
				technique.set(Texture);
				technique.set(AlphaTest);
			}
			if (Any(a_leaf, kLODObjects, kHDLODObjects))
				technique.set(LodObject);
			if (Any(a_leaf, kTreeAnim))
				technique.set(TreeAnim);
			return technique.underlying();
		}

		void FromValues(const Snapshot::PrecipitationOcclusion::MapCamera& a_values, Api::OcclusionCamera& a_camera)
		{
			if (!a_values.valid)
				return;
			a_camera.valid = true;
			a_camera.world = a_values.world;
			a_camera.frustum = a_values.frustum;
			a_camera.port = a_values.port;
		}
	}

	std::uint32_t SkylightingTechnique(const Api::OccluderLeaf& a_leaf)
	{
		if (Any(a_leaf, kSkinned) && !Any(a_leaf, kTreeAnim))
			return 0;
		if (a_leaf.referenced) {
			// The nearest fade node's BSX flags.
			using Bsx = RE::BSXFlags::Flag;
			constexpr auto kRejected = static_cast<std::int32_t>(Bsx::kRagdoll) | static_cast<std::int32_t>(Bsx::kDynamic) |
			                           static_cast<std::int32_t>(Bsx::kAddon) | static_cast<std::int32_t>(Bsx::kNeedsTransformUpdate) |
			                           static_cast<std::int32_t>(Bsx::kMagicShaderParticles) | static_cast<std::int32_t>(Bsx::kLights) |
			                           static_cast<std::int32_t>(Bsx::kBreakable) | static_cast<std::int32_t>(Bsx::kSearchedBreakable);
			const std::int32_t bsx = a_leaf.NearestFadeNodeBsx();
			if (bsx != -1 && (bsx & kRejected))
				return 0;
		}
		if (!Any(a_leaf, kZBufferWrite) || Any(a_leaf, kRefraction, kTempRefraction, kLODLandscape, kEyeReflect, kDecal, kDynamicDecal))
			return 0;
		return DepthTechnique(a_leaf);
	}

	std::uint32_t PrecipitationTechnique(const Api::OccluderLeaf& a_leaf)
	{
		if (Any(a_leaf, kSkinned))
			return 0;
		if (!Any(a_leaf, kZBufferWrite) ||
			Any(a_leaf, kRefraction, kTempRefraction, kMultiTextureLandscape, kNoLODLandBlend, kLODLandscape, kEyeReflect, kDecal, kDynamicDecal))
			return 0;
		return DepthTechnique(a_leaf);
	}

	std::uint32_t EnginePrecipitationTechnique(const Api::OccluderLeaf& a_leaf)
	{
		// The engine's GetPrecipitationOcclusionMapRenderPasses (vfunc 0x2D, AE 106519): no size test, and tree animation and
		// anisotropic lighting occlude nothing. It writes the same depth as DepthTechnique.
		if (!Any(a_leaf, kZBufferWrite) || Any(a_leaf, kSkinned, kRefraction, kTempRefraction, kMultiTextureLandscape, kNoLODLandBlend, kLODLandscape,
											   kEyeReflect, kTreeAnim, kDecal, kDynamicDecal, kAnisotropicLighting))
			return 0;
		return DepthTechnique(a_leaf);
	}

	void PrecipitationCamera(Api::OcclusionCamera& a_camera)
	{
		// Placed for the drawn camera, as the rain and snow are.
		if (const auto* block = Snapshot::PrecipitationOcclusion::Current())
			FromValues(Snapshot::PrecipitationOcclusion::DrawnMask(*block), a_camera);
	}

	void SkyCamera(Api::OcclusionCamera& a_camera)
	{
		FromValues(globals::features::skylighting.occlusionCamera, a_camera);
	}
}
