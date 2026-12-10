#include "LandAttachLockFix.h"
#include "Snapshot/EngineReads.h"

namespace
{
	/** @brief BGSTerrainManager's recursive lock, held by the terrain manager update from before its LOD swaps to after their drain. */
	RE::BSSpinLock& TerrainManagerLock()
	{
		static REL::Relocation<RE::BSSpinLock*> lock{ REL::RelocationID(516179, 402330) };
		return *lock.get();
	}

	/** @brief The thread that holds the lock, 0 when none (BSSpinLock's first word). */
	std::uint32_t LockOwner(const RE::BSSpinLock& a_lock)
	{
		return reinterpret_cast<const volatile std::uint32_t*>(&a_lock)[0];
	}

	/** @brief Whether a_land's cell is in TES's grid of attached cells, the cells TES::InitDistantTextureBlending walks. */
	bool InGrid(const RE::TESObjectLAND* a_land)
	{
		const auto* cell = a_land ? a_land->parentCell : nullptr;
		const auto* tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
		const auto* grid = tes ? tes->gridCells : nullptr;
		if (!cell || !grid || !grid->cells)
			return false;
		const auto end = grid->cells + grid->length * grid->length;
		return std::find(grid->cells, end, cell) != end;
	}

	std::atomic<std::uint32_t> waits = 0;
	constexpr std::uint32_t kLoggedWaits = 16;

	struct AttachQuadMeshes
	{
		static void thunk(RE::TESObjectLAND* a_land, bool a_withCollision)
		{
			if (!InGrid(a_land)) {
				func(a_land, a_withCollision);
				return;
			}
			auto& lock = TerrainManagerLock();
			const std::uint32_t owner = LockOwner(lock);
			const bool contended = owner != 0 && owner != GetCurrentThreadId();
			const auto start = std::chrono::steady_clock::now();
			lock.Lock();
			if (contended) {
				const std::uint32_t n = waits.fetch_add(1, std::memory_order_relaxed) + 1;
				if (n <= kLoggedWaits) {
					const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
					logger::info("[Engine Fixes] Land Attach Lock: land {:08X} waited {:.2f} ms for the terrain manager update on thread {} ({} waits)",
						a_land->GetFormID(), ms, owner, n);
				}
			}
			func(a_land, a_withCollision);
			lock.Unlock();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void LandAttachLockFix::Install()
{
	stl::detour_thunk<AttachQuadMeshes>(REL::RelocationID(18334, 18750));
}
