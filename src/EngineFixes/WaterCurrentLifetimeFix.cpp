#include "WaterCurrentLifetimeFix.h"

#include <atomic>

namespace
{
	std::atomic<bool> g_clearedLogged{ false };

	struct WaterDataDelete
	{
		static void* thunk(RE::ExtraWaterData* a_this, std::uint32_t a_flags)
		{
			if (const auto* currents = a_this ? a_this->currentArray : nullptr) {
				// The list of water phantom nodes. +0x28: the next node. +0x38: the node's current array. The engine adds, removes and walks
				// them without a lock, so there is none to take. This runs on the thread that runs the game's update.
				static const auto* nodes = reinterpret_cast<const std::uintptr_t*>(REL::RelocationID(516218, 402382).address());
				for (auto node = *nodes; node; node = *reinterpret_cast<std::uintptr_t*>(node + 0x28)) {
					auto& zones = *reinterpret_cast<const void**>(node + 0x38);
					if (zones == currents) {
						zones = nullptr;
						if (!g_clearedLogged.exchange(true, std::memory_order_relaxed))
							logger::info("[Engine Fixes] Water Current Lifetime: cleared a freed current array from a water phantom");
					}
				}
			}
			return func(a_this, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

EngineFix::Result WaterCurrentLifetimeFix::Install()
{
	stl::write_vfunc<0, WaterDataDelete>(RE::VTABLE_ExtraWaterData[0]);
	return Result::Applied;
}
