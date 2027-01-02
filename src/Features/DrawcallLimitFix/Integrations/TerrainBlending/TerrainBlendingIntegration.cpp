#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "Features/DrawcallLimitFix/Integrations/TerrainBlending/TerrainBlending.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "ShaderCache.h"

#include "Features/TerrainBlending.h"
#include "Features/TerrainBlending/TerrainBlendingPasses.h"
#include "RenderGraph/FrameAnchors.h"

#include <cstdint>

namespace DCLF::Integrations::TerrainBlending
{
	namespace
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;

		// Any thread. False with the terrain virtual texture on: the terrain then draws opaque with the rest, and objects fade into it.
		bool DefersTerrain()
		{
			return globals::features::terrainBlending.BlendsDepth();
		}

		// Empty while the mask does not hold the terrain, which no draw blends then.
		std::string_view MaskId()
		{
			return DefersTerrain() && ::TerrainBlendingPasses::Get().Holds() ? ::TerrainBlendingPasses::kMaskId : std::string_view{};
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterClassifyInput({ .input = Api::ClassifyInput::TerrainHeld, .sample = &DefersTerrain });
			// The terrain blocks draw after the opaque and decal draws with blend mode 1, LESS_EQUAL and depth writes, then the no-blend meshes
			// with EQUAL, before the blended decals. Blocks past the blend distance are in the same group: no terrain depth lies under them, so
			// the mask holds their own depth and their alpha is 1.
			a_context.RegisterHeldGroup({ .heldWhile = Api::ClassifyInput::TerrainHeld, .slot = kTerrainRange, .name = "terrain", .order = 2, .propertyFlags = static_cast<std::uint64_t>(Flag::kMultiTextureLandscape) });
			a_context.RegisterHeldGroup({ .heldWhile = Api::ClassifyInput::TerrainHeld, .slot = kNoBlendRange, .name = "terrain-no-blend", .order = 3, .propertyFlags = static_cast<std::uint64_t>(Flag::kNoTransparencyMultiSample) });
			a_context.RegisterFrameTexture({ .name = "terrain blending mask", .textureRegister = 55, .graphResources = { ::TerrainBlendingPasses::kMaskId }, .graphId = &MaskId });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "terrain blending", .install = &Install, .status = [] { return FeatureStatus(globals::features::terrainBlending); } };
	}
}

namespace SceneRenderer::Api
{
	// The near blocks are drawn twice in the depth segment: into the terrain depth and, offset, into the main depth.
	bool NearTwinTest(float (&a_eyeDistance)[4])
	{
		if (!DCLF::Integrations::TerrainBlending::DefersTerrain())
			return false;
		const auto& terrainEye = globals::features::terrainBlending.eyePosition;
		a_eyeDistance[0] = terrainEye.x;
		a_eyeDistance[1] = terrainEye.y;
		a_eyeDistance[2] = terrainEye.z;
		a_eyeDistance[3] = ::TerrainBlending::kBlendDistance;
		return true;
	}

	FrameAnchors::Texture NearTwinDepth()
	{
		return globals::features::terrainBlending.loaded ? ::TerrainBlendingPasses::Get().TerrainDepthGraph() : FrameAnchors::Texture();
	}
}
