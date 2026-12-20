// Extended Materials: its height pyramid array (t24), a frame texture. The render thread's callback reads the feature live.
//
// DCLF's draws read slice 0 only, the full-range pyramid, since nothing carries a draw's slices (Permutation.hlsli). That keeps
// the trace correct without its empty-space skipping. Slice 0 is uploaded when the array is made, so it holds data in every mode,
// native included, where the other slices are never built (HeightPyramidCache::CanBuild).

#include "Features/DrawcallLimitFix/Integrations/ExtendedMaterials/ExtendedMaterials.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/ExtendedMaterials.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Integrations::ExtendedMaterials
{
	static_assert(kHeightPyramidsRegister == HeightPyramidCache::kTextureSlot, "the frame texture must sit where Lighting declares the array");

	namespace
	{
		// The array PrepareHeightPyramids binds at t24 for every D3D11 Lighting draw. Made once at setup.
		// Null without the feature or the array, which leaves the null texture: the captured view could be another feature's.
		void* HeightPyramidsView()
		{
			const auto& extendedMaterials = globals::features::extendedMaterials;
			return extendedMaterials.loaded ? extendedMaterials.heightPyramids.SRV() : nullptr;
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "extended materials height pyramids", .textureRegister = kHeightPyramidsRegister, .view = &HeightPyramidsView });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "extended materials", .install = &Install, .status = [] { return FeatureStatus(globals::features::extendedMaterials); } };
	}
}
