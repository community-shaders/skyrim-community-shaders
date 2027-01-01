#include "LandAttachFix.h"
#include "Snapshot/EngineReads.h"

#include <optional>

namespace
{
	/** @brief BGSTerrainManager's recursive lock, held from before its LOD swaps to after their drain. */
	RE::BSSpinLock& TerrainManagerLock()
	{
		static REL::Relocation<RE::BSSpinLock*> lock{ REL::RelocationID(516179, 402330) };
		return *lock.get();
	}

	/** @brief Whether TES::InitDistantTextureBlending walks a_land's cell. */
	bool InGrid(const RE::TESObjectLAND* a_land)
	{
		const auto* cell = a_land ? a_land->parentCell : nullptr;
		const auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
		const auto* grid = tes ? tes->gridCells : nullptr;
		if (!cell || !grid || !grid->cells)
			return false;
		const auto end = grid->cells + grid->length * grid->length;
		return std::find(grid->cells, end, cell) != end;
	}

	// The attach this thread is in. Cell loader threads attach land too, so it is per thread.
	struct AttachScope
	{
		RE::TESObjectLAND::LoadedLandData* data = nullptr;
		std::uint8_t built = 0;  // bit q: quadrant q was built in this attach
	};
	thread_local AttachScope attachScope;

	struct AttachQuadMeshes
	{
		static void thunk(RE::TESObjectLAND* a_land, bool a_withCollision)
		{
			std::optional<RE::BSSpinLockGuard> guard;
			if (InGrid(a_land))
				guard.emplace(TerrainManagerLock());
			// Nested attaches keep the outer scope.
			const AttachScope outer = attachScope;
			attachScope = { a_land ? a_land->loadedData : nullptr };
			func(a_land, a_withCollision);
			attachScope = outer;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateQuadGeometry
	{
		static RE::BSTriShape* thunk(RE::TESObjectLAND::LoadedLandData* a_data, std::uint32_t a_quad)
		{
			auto& scope = attachScope;
			if (a_quad >= 4 || !a_data || a_data != scope.data)
				return func(a_data, a_quad);
			// The caller stores the result in geom[quad]; an equal pointer is left as it is.
			if ((scope.built >> a_quad) & 1) {
				if (auto* shape = a_data->geom[a_quad].get())
					return shape;
			}
			auto* shape = func(a_data, a_quad);
			if (shape)
				scope.built |= static_cast<std::uint8_t>(1u << a_quad);
			return shape;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

EngineFix::Result LandAttachFix::Install()
{
	stl::detour_thunk<AttachQuadMeshes>(REL::RelocationID(18334, 18750));
	if (!Detoured<AttachQuadMeshes>())
		return Refuse("TESObjectLAND::AttachQuadMeshes could not be hooked");
	stl::detour_thunk<CreateQuadGeometry>(REL::RelocationID(18380, 18806));
	if (!Detoured<CreateQuadGeometry>())
		return Refuse("the land quadrants' build could not be hooked; attaches still take the terrain manager's lock");
	return Result::Applied;
}
