// Where drawn water hangs (SE 1.5.97 and AE 1.6.1170):
// - Unified Water's tiles and vanilla LOD water: TES::objLODWaterRoot (TES +0x90), the "WaterLOD" node BGSTerrainManager hands out
//   (516171 / 402322). TESWaterSystem::AddLODWater (SE 31404) and Unified Water's BGSTerrainBlock_Attach use AttachChild.
// - Procedural water: TESWaterSystem::waterRoot (+0x90), under TES::objRoot. AddWater (SE 31388) attaches BGSAutoWater's clones there.
// - Cell water and water inside statics (a horse trough): under objRoot's BSMultiBoundNode children, which Core already tracks as category
//   nodes. An entry has one category node, the nearest, so nothing is tracked twice.

#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Snapshot/EngineReads.h"

#include <atomic>

namespace DCLF::Features::Water::WaterScene
{
	namespace
	{
		// Keys only: the census compares them, never dereferences them.
		std::atomic<const void*> listedWaterLod{ nullptr };
		std::atomic<const void*> listedWaterSystem{ nullptr };

		/** @brief Game thread, every update and at each category capture. */
		void GatherRoots(Api::CategoryRootSink& a_sink)
		{
			RE::NiNode* lod = nullptr;
			RE::NiNode* system = nullptr;
			if (const auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton()))
				lod = tes->objLODWaterRoot;
			if (const auto* water = CS_ENGINE_READ(Water, RE::TESWaterSystem::GetSingleton()))
				system = water->waterRoot.get();
			listedWaterLod.store(lod, std::memory_order_relaxed);
			listedWaterSystem.store(system, std::memory_order_relaxed);
			a_sink.Add(lod);
			a_sink.Add(system);
		}
	}

	Roots ListedRoots()
	{
		return { listedWaterLod.load(std::memory_order_relaxed), listedWaterSystem.load(std::memory_order_relaxed) };
	}

	void Install(Api::InstallContext& a_context)
	{
		a_context.RegisterCategoryRoots({ .gather = &GatherRoots });
		RegisterPort(a_context);
		RegisterCensus(a_context);
		RegisterRows(a_context);
	}
}
