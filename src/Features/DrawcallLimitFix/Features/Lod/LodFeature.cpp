// Registers object and terrain LOD under TES::lodLandRoot, the LOD gates and object LOD's segment events.

#include "Features/DrawcallLimitFix/Features/Lod/Lod.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodCoverComponent.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodGateComponent.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodGates.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodSegmentEvents.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodSegments.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeLodWind.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/Views.h"
#include "Snapshot/EngineReads.h"

#include "ShaderCache.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>
#include <vector>

namespace DCLF::Features::Lod
{
	namespace
	{
		using Technique = SIE::ShaderCache::LightingShaderTechniques;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;

		// Object LOD is a BSSubIndexTriShape and terrain LOD is a land block's BSTriShape.
		constexpr std::uint64_t kObjectLodFlags = static_cast<std::uint64_t>(Flag::kLODObjects) | static_cast<std::uint64_t>(Flag::kHDLODObjects);
		constexpr std::uint64_t kTerrainLodFlags = static_cast<std::uint64_t>(Flag::kLODLandscape);
		constexpr auto kSubIndexTriShape = static_cast<std::uint8_t>(RE::BSGeometry::Type::kSubIndexTriShape);
		constexpr auto kTriShape = static_cast<std::uint8_t>(RE::BSGeometry::Type::kTriShape);

		// Holds the terrain manager's LOD blocks, one BSMultiBoundNode each, attached and detached as the camera moves.
		RE::NiNode* LodLandRoot()
		{
			const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
			return tes ? tes->lodLandRoot : nullptr;
		}

		bool LodRootsOwned(const Api::ViewRootFrame&)
		{
			return Extensions::ObjectClassOn(Api::ObjectClass::LodObjects) && Extensions::ObjectClassOn(Api::ObjectClass::LodTerrain);
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterObjectClass({ .objectClass = Api::ObjectClass::LodObjects, .categoryRoot = &LodLandRoot });
			a_context.RegisterObjectClass({ .objectClass = Api::ObjectClass::LodTerrain, .categoryRoot = &LodLandRoot });
			a_context.RegisterViewRoot({ .root = kOwnedRoot, .owned = &LodRootsOwned });
			// Object LOD sub-index shapes are drawn as tri-shapes over their visible segment ranges. A block's shapes without the LOD
			// flags, such as DynDOLOD's tree LOD and passthru shapes, are object LOD too: they draw with their own technique, never cast,
			// and stay out of the water reflection, which the engine draws with the LOD techniques only. DCLF draws no other sub-index shape.
			for (const auto technique : { Technique::LODObjects, Technique::LODObjectHD })
				a_context.RegisterTechnique({ .technique = static_cast<std::uint32_t>(technique), .propertyFlags = kObjectLodFlags, .geometryType = kSubIndexTriShape });
			a_context.RegisterGeometryType({ .geometryType = kSubIndexTriShape, .ported = true, .propertyFlags = kObjectLodFlags, .rootClass = static_cast<std::uint8_t>(Api::ObjectClass::LodObjects), .ranges = &LodSegments::DrawnRanges,
				// Tree Wind sways DynDOLOD's tree shapes.
				.copy = &TreeWind::CopyLodShape });
			for (const auto technique : { Technique::LODLand, Technique::LODLandNoise })
				a_context.RegisterTechnique({ .technique = static_cast<std::uint32_t>(technique), .propertyFlags = kTerrainLodFlags, .geometryType = kTriShape });
			// The gates register first, so their component runs before the segments' and every later feature's.
			Gates::RegisterGates(a_context);
			RegisterSegmentChannel(a_context);
			Covers::Register(a_context);
		}
	}

	Api::Feature Feature()
	{
		return { .name = "lod", .install = &Install, .earlyHooks = &InstallWriteHooks, .preflight = &LodGates::Preflight };
	}
}
