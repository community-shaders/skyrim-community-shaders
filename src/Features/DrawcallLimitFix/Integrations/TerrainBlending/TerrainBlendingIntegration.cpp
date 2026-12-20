// Terrain Blending: the classify input, its held groups, its mask (t55),
// the scene depth (t17) and its near depth twin. Callbacks read the feature live.

#include "Features/DrawcallLimitFix/Integrations/TerrainBlending/TerrainBlending.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "ShaderCache.h"

#include "Features/TerrainBlending.h"
#include "Features/TerrainBlending/ORGTerrainBlending.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Integrations::TerrainBlending
{
	namespace
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;

		// Any thread. Whether Terrain Blending draws its terrain after the opaque pass in a frame DCLF draws.
		// Classification takes it once per pass and a change drops the verdicts.
		bool DefersTerrain()
		{
			// The test Terrain Blending's own depth pass and replay make: the adopted Enabled the frame follows, without the terrain
			// virtual texture. While DCLF draws the world its depth pass leaves the virtual texture off (DCLF's land and objects never
			// read it), so this follows the adopted Enabled.
			return globals::features::terrainBlending.BlendsDepth();
		}

		// The mask (t55) is bound by its replay after this epoch, so it is named here instead of captured.
		// By the colour epoch it holds the Z-prepass's main depth. Null while it does not hold the terrain, so the captured view.
		// On the ORG path the mask is the graph mask's export, so commits read it ordered after the blend.
		void* MaskView()
		{
			return DefersTerrain() ? globals::features::terrainBlending.GetMaskSRV() : nullptr;
		}

		// Its terrain depth shares the main depth's description. The Z-prepass draws near terrain blocks into it as its depth hook does.
		void* TerrainDepthTarget()
		{
			const auto& terrainBlending = globals::features::terrainBlending;
			return terrainBlending.loaded && terrainBlending.terrainDepth.texture ? terrainBlending.terrainDepth.texture : nullptr;
		}

		// Its terrain depth as the graph owns it on the ORG path. Null means a D3D11 texture to import.
		std::shared_ptr<org::ExternalTextureResource> TerrainDepthGraph()
		{
			return globals::features::terrainBlending.loaded ? ::ORGTerrainBlending::Get().TerrainDepthGraph() : nullptr;
		}

		// Its near test with its depth-pass eye, for the terrain group 1 twin buckets.
		bool NearTest(float (&a_eyeDistance)[4])
		{
			if (!DefersTerrain())
				return false;
			const auto& terrainEye = globals::features::terrainBlending.eyePosition;
			a_eyeDistance[0] = terrainEye.x;
			a_eyeDistance[1] = terrainEye.y;
			a_eyeDistance[2] = terrainEye.z;
			a_eyeDistance[3] = ::TerrainBlending::kTerrainDepthDistance;
			return true;
		}

		void Install(Api::InstallContext& a_context)
		{
			// Switching it moves the terrain and its no-blend meshes between their held groups and the native loop.
			const auto defers = a_context.RegisterClassifyInput({ .name = "terrain blending defers", .sample = &DefersTerrain });
			// While Terrain Blending holds the terrain, it redraws every terrain pass blended with its own depth state, so DCLF draws the
			// terrain the same way in its terrain group, as Terrain Blending does: its near blocks' depth into its terrain depth and, offset,
			// into the main depth, and its colour blended after the opaque and decal draws, then the meshes it redraws after the terrain.
			// The terrain blocks use blend mode 1 with LESS_EQUAL and depth writes, and the no-blend meshes after them EQUAL, replayed before the blended decals.
			// Each draw keeps its own alpha test and cull mode (its object row and key), as Terrain Blending's replay restores each pass's.
			// Terrain Blending draws blocks past its blend distance without blending. DCLF blends them in the same group: no terrain depth
			// lies under them, so the mask holds their own depth, their alpha is 1, and blending writes what the unblended draw writes.
			a_context.RegisterHeldGroup({ .heldWhile = defers, .slot = kTerrainRange, .name = "terrain", .order = 2,
				.propertyFlags = static_cast<std::uint64_t>(Flag::kMultiTextureLandscape) });
			a_context.RegisterHeldGroup({ .heldWhile = defers, .slot = kNoBlendRange, .name = "terrain-no-blend", .order = 3,
				.propertyFlags = static_cast<std::uint64_t>(Flag::kNoTransparencyMultiSample) });
			// Its mask, t55, each colour commit.
			a_context.RegisterFrameTexture({ .name = "terrain blending mask", .textureRegister = kMaskRegister, .view = &MaskView,
				.capturedWhenNull = true, .graphResources = { ::ORGTerrainBlending::kMaskId } });
			// t17 has no view of its own. The colour commit reads the captured view and the faces null.
			// On the ORG path that view is the 16-bit blended depth's export from the depth pass until the deferred pass's final depth.
			a_context.RegisterFrameTexture({ .name = "terrain blending scene depth", .textureRegister = kSceneDepthRegister,
				.graphResources = { ::ORGTerrainBlending::kBlendedDepth16Id } });
			// Its near blocks are drawn twice in the depth segment: into its terrain depth and, offset, into the main depth.
			a_context.RegisterNearTwin({ .name = "Terrain Blending's terrain depth", .debugName = "DCLF terrain blending depth",
				.resource = "cs.dclf.terrain-blending-depth", .target = &TerrainDepthTarget, .nearTest = &NearTest, .graph = &TerrainDepthGraph });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "terrain blending", .install = &Install, .status = [] { return FeatureStatus(globals::features::terrainBlending); } };
	}
}
