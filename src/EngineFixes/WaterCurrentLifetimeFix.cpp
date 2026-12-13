#include "WaterCurrentLifetimeFix.h"

#include "Testing/Testing.h"

#include <atomic>

namespace
{
	std::atomic<std::uint64_t> g_cleared{ 0 };

	struct WaterDataDelete
	{
		static void* thunk(RE::ExtraWaterData* a_this, std::uint32_t a_flags)
		{
			if (const auto* currents = a_this ? a_this->currentArray : nullptr) {
				// BGSWaterCollisionManager's list of water phantom nodes: each node's next at +0x28.
				static const auto* nodes = reinterpret_cast<const std::uintptr_t*>(REL::RelocationID(516218, 402382).address());
				for (auto node = *nodes; node; node = *reinterpret_cast<std::uintptr_t*>(node + 0x28)) {
					auto& zones = *reinterpret_cast<const void**>(node + 0x38);
					if (zones == currents) {
						zones = nullptr;
						g_cleared.fetch_add(1, std::memory_order_relaxed);
					}
				}
			}
			return func(a_this, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void WaterCurrentLifetimeFix::Install()
{
	REL::Relocation<std::uintptr_t> waterData{ RE::VTABLE_ExtraWaterData[0] };
	WaterDataDelete::func = waterData.write_vfunc(0, WaterDataDelete::thunk);
	::Testing::RegisterExitReport([] { logger::info("[Engine Fixes] water phantoms cleared of a freed current array: {}", g_cleared.load()); });
}
