#include "BipedRootLifetimeFix.h"
#include "Snapshot/Holders.h"

#include <mutex>
#include <unordered_map>

namespace
{
	/** @brief The same node twice when no fade node is above the skeleton root. */
	struct Pin
	{
		RE::NiPointer<RE::NiAVObject> root3D;
		RE::NiPointer<RE::NiNode> skeletonRoot;
	};

	/** @brief By the bipeds in the GarbageCollector's queue. */
	struct Pins
	{
		std::mutex lock;
		std::unordered_map<const RE::BipedAnim*, Pin> bipeds;
	};

	Pins& GetPins()
	{
		static Pins pins;
		return pins;
	}

	[[maybe_unused]] const bool g_bipedPinHolders = ::Snapshot::Holders::Register({ .name = "BipedRootLifetimeFix.Pins", .bound = ::Snapshot::Holders::Bound::Record, .side = ::Snapshot::Holders::Side::Any, .count = [] {
																					   auto& pins = GetPins();
																					   std::scoped_lock lock(pins.lock);
																					   return ::Snapshot::Holders::Count{ .items = pins.bipeds.size() };
																				   },
		.holds = "a queued biped's 3D root and skeleton root, held until the biped is destroyed" });

	/** @brief The nearest fade node at or above the skeleton root, or the skeleton root. Not the topmost node: the 3D may still be in its cell. */
	RE::NiAVObject* Root3D(RE::NiNode* a_skeletonRoot)
	{
		for (RE::NiAVObject* node = a_skeletonRoot; node; node = node->parent)
			if (node->AsFadeNode())
				return node;
		return a_skeletonRoot;
	}

	/** @brief GarbageCollector's biped queue add (SE 35497 / AE 36464), from Character::SetBiped. */
	struct QueueBiped
	{
		static void thunk(void* a_collector, RE::BSTSmartPointer<RE::BipedAnim>* a_biped)
		{
			if (auto* biped = a_biped ? a_biped->get() : nullptr; biped && biped->root) {
				// Before the call: the add may destroy the biped at once (a thread that does not defer), and the destructor drops the
				// pin. Set3D still holds the 3D here, so the walk up from the skeleton root is safe.
				Pin pin{ RE::NiPointer<RE::NiAVObject>(Root3D(biped->root)), RE::NiPointer<RE::NiNode>(biped->root) };
				auto& pins = GetPins();
				std::scoped_lock lock(pins.lock);
				pins.bipeds.insert_or_assign(biped, std::move(pin));
			}
			func(a_collector, a_biped);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief BipedAnim::RemoveAllParts (SE 15494 / AE 15659), which starts every way to destroy a biped. The compiler copied the destructor
	 * into the smart pointer's release, so it can't be hooked. A biped that is still referenced only loses its parts here and keeps its pins.
	 */
	struct RemoveAllParts
	{
		static void thunk(RE::BipedAnim* a_biped)
		{
			if (static_cast<std::int32_t>(reinterpret_cast<const volatile std::uint32_t*>(a_biped)[0]) > 0) {
				func(a_biped);
				return;
			}
			Pin pin;
			{
				auto& pins = GetPins();
				std::scoped_lock lock(pins.lock);
				if (const auto found = pins.bipeds.find(a_biped); found != pins.bipeds.end()) {
					pin = std::move(found->second);
					pins.bipeds.erase(found);
				}
			}
			func(a_biped);
			// The pins' release can run the 3D's destructor here, outside the lock.
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

EngineFix::Result BipedRootLifetimeFix::Install()
{
	// The removal's hook first: a pin taken without it would never be dropped.
	stl::detour_thunk<RemoveAllParts>(REL::RelocationID(15494, 15659));
	if (!Detoured<RemoveAllParts>())
		return Refuse("BipedAnim::RemoveAllParts could not be hooked");
	stl::detour_thunk<QueueBiped>(REL::RelocationID(35497, 36464));
	if (!Detoured<QueueBiped>())
		return Refuse("the garbage collector's biped queue could not be hooked");
	return Result::Applied;
}
