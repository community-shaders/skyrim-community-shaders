#pragma once

// The engine state that both the LOD gates and the LOD covers read.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Features::Lod
{
	/** @brief The terrain manager's recursive lock, held by the engine around its LOD swaps. It also guards the gates' and covers' state. */
	struct TerrainLock
	{
		RE::BSSpinLockGuard guard{ RE::BGSTerrainManager::GetCameraTerrainLock() };
	};

	/** @brief The engine's test of a queued LOD handle's state (+0x0C): its block is loaded. */
	inline bool HandleLoaded(std::uint32_t a_state)
	{
		return (((a_state & 0x70000000u) + 0xD0000000u) & 0xEFFFFFFFu) == 0;
	}

	/** @brief Set by TES::SetLoadingScreen. Its close runs the LOD's full update, then clears it. */
	inline bool LoadScreenUp()
	{
		static const REL::Relocation<const volatile std::uint8_t*> up{ RELOCATION_ID(516108, 402259) };
		return *up.get() != 0;
	}
}
