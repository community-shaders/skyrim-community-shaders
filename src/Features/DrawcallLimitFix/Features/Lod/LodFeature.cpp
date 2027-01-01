#include "Features/DrawcallLimitFix/Features/Lod/Lod.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodCoverComponent.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodGateComponent.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodGates.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodSegmentHooks.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodSegments.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeLodWind.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/Views.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "ShaderCache.h"

#include <cstdint>
#include <vector>

namespace DCLF::Features::Lod
{
	namespace
	{
		using Technique = SIE::ShaderCache::LightingShaderTechniques;

		constexpr auto kSubIndexTriShape = static_cast<std::uint8_t>(RE::BSGeometry::Type::kSubIndexTriShape);
		constexpr auto kSubIndexLandTriShape = static_cast<std::uint8_t>(RE::BSGeometry::Type::kSubIndexLandTriShape);

		void DrawnLandRanges(const void* a_shape, std::vector<Api::EntryRange>& a_out) { LodSegments::DrawnRanges(a_shape, a_out, true); }
		void DrawnShapeRanges(const void* a_shape, std::vector<Api::EntryRange>& a_out) { LodSegments::DrawnRanges(a_shape, a_out); }

		// Holds the terrain manager's LOD blocks, one BSMultiBoundNode each, attached and detached as the camera moves.
		RE::NiNode* LodLandRoot()
		{
			const auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
			return tes ? tes->lodLandRoot : nullptr;
		}

		void Install(Api::InstallContext& a_context)
		{
			const auto landRoot = a_context.RegisterCategoryRoots({ .root = &LodLandRoot });
			a_context.RegisterViewRoot({ .root = kOwnedRoot, .owned = [](const Api::ViewRootFrame&) { return true; } });
			// Object LOD sub-index shapes are drawn as tri-shapes over their visible segment ranges. A block's shapes without the LOD
			// flags, such as DynDOLOD's tree LOD and passthru shapes, are object LOD too: they draw with their own technique, never cast,
			// and stay out of the water reflection, which the engine draws with the LOD techniques only. A sub-index shape elsewhere is drawn
			// over its visible segments like any other shape.
			for (const auto technique : { Technique::LODObjects, Technique::LODObjectHD })
				a_context.RegisterTechnique({ .technique = static_cast<std::uint32_t>(technique) });
			a_context.RegisterGeometryType({ .geometryType = kSubIndexTriShape, .categoryRoot = landRoot, .ranges = &DrawnShapeRanges,
				// Tree Wind sways DynDOLOD's tree shapes.
				.copy = &TreeWind::CopyLodShape });
			a_context.RegisterGeometryType({ .geometryType = kSubIndexLandTriShape, .ranges = &DrawnLandRanges });
			for (const auto technique : { Technique::LODLand, Technique::LODLandNoise })
				a_context.RegisterTechnique({ .technique = static_cast<std::uint32_t>(technique) });
			// The gates register first, so their component runs before the covers' and every later feature's.
			Gates::RegisterGates(a_context);
			Covers::Register(a_context);
		}
	}

	Api::Feature Feature()
	{
		return { .name = "lod", .install = &Install, .earlyHooks = &InstallWriteHooks, .preflight = &LodGates::Preflight };
	}
}
