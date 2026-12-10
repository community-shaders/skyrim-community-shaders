#include "BipedRootLifetimeFix.h"

#include "Testing/Testing.h"

#include <atomic>
#include <mutex>
#include <unordered_map>

namespace
{
	/** @brief The roots of the bipeds in the GarbageCollector's queue, each held until its biped's destructor. */
	struct Pins
	{
		std::mutex lock;
		std::unordered_map<const RE::BipedAnim*, RE::NiPointer<RE::NiNode>> roots;
	};

	Pins& GetPins()
	{
		static Pins pins;
		return pins;
	}

	std::atomic<std::uint64_t> g_queued{ 0 };         // bipeds whose root was pinned on entering the queue
	std::atomic<std::uint64_t> g_lastReference{ 0 };  // destructors that ran while the pin was the root's only reference
	std::atomic<std::uint64_t> g_weaponLookups{ 0 };  // of those, ones with an attached weapon, whose removal looks its bone up on the root
	std::atomic<std::uint64_t> g_heldBelowRoot{ 0 };  // of those, ones where a node between the weapon and the root had another holder
	constexpr std::uint64_t kLoggedHolds = 4;

	std::uint32_t References(const RE::NiRefObject* a_object)
	{
		return reinterpret_cast<const volatile std::uint32_t*>(reinterpret_cast<const std::byte*>(a_object) + 0x8)[0];
	}

	/**
	 * @brief Counts a destructor whose root only the pin kept alive. A weapon part whose 3D still has a parent makes the destructor
	 * look its bone up on the root; a node on the weapon's parent chain with a reference besides its parent's would have outlived
	 * the root without the pin, so the weapon's parent would not have been cleared. The root is alive here (pinned), so the chain up
	 * to it is intact.
	 */
	void CountLastReference(const RE::BipedAnim& a_biped, const RE::NiNode& a_root)
	{
		g_lastReference.fetch_add(1, std::memory_order_relaxed);
		const auto check = [&](const RE::BIPOBJECT& a_object) {
			const auto* clone = a_object.partClone.get();
			if (!a_object.item || !a_object.item->IsWeapon() || !clone || !clone->parent)
				return false;
			g_weaponLookups.fetch_add(1, std::memory_order_relaxed);
			for (const RE::NiAVObject* node = clone->parent; node && node != &a_root; node = node->parent) {
				if (References(node) > 1) {
					const auto n = g_heldBelowRoot.fetch_add(1, std::memory_order_relaxed) + 1;
					if (n <= kLoggedHolds)
						logger::info("[Engine Fixes] Biped Root Lifetime: a biped outlived its root's other references; '{}' under it has {} references (weapon '{}')",
							node->name.c_str(), References(node), clone->name.c_str());
					return true;
				}
			}
			return true;
		};
		for (const auto& object : a_biped.objects)
			if (check(object))
				return;
		for (const auto& object : a_biped.bufferedObjects)
			if (check(object))
				return;
	}

	/** @brief GarbageCollector's biped queue add (SE 35497 / AE 36464), from Character::SetBiped. Takes the slot's biped. */
	struct QueueBiped
	{
		static void thunk(void* a_collector, RE::BSTSmartPointer<RE::BipedAnim>* a_biped)
		{
			if (auto* biped = a_biped ? a_biped->get() : nullptr; biped && biped->root) {
				// Before the call: the add may destroy the biped at once (a thread that does not defer), and the destructor drops the pin.
				auto& pins = GetPins();
				std::scoped_lock lock(pins.lock);
				pins.roots.insert_or_assign(biped, RE::NiPointer<RE::NiNode>(biped->root));
				g_queued.fetch_add(1, std::memory_order_relaxed);
			}
			func(a_collector, a_biped);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief BipedAnim::Dtor (SE 15491 / AE 15656): removes the parts, then the pin on the root goes. */
	struct DestroyBiped
	{
		static void thunk(RE::BipedAnim* a_biped)
		{
			RE::NiPointer<RE::NiNode> root;
			{
				auto& pins = GetPins();
				std::scoped_lock lock(pins.lock);
				if (const auto found = pins.roots.find(a_biped); found != pins.roots.end()) {
					root = std::move(found->second);
					pins.roots.erase(found);
				}
			}
			if (root && References(root.get()) == 1)
				CountLastReference(*a_biped, *root);
			func(a_biped);
			// The root's release can run its destructor here, outside the lock, as the Garbage job's NiObject queue would.
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void BipedRootLifetimeFix::Install()
{
	// The destructor's hook first: a pin taken without it would never be dropped.
	stl::detour_thunk<DestroyBiped>(REL::RelocationID(15491, 15656));
	if (!DestroyBiped::func.address())
		return;
	stl::detour_thunk<QueueBiped>(REL::RelocationID(35497, 36464));
	::Testing::RegisterExitReport([] {
		::Testing::SetReport("biped_root_lifetime", { { "queued", g_queued.load() }, { "last_reference", g_lastReference.load() },
														{ "weapon_lookups", g_weaponLookups.load() }, { "held_below_root", g_heldBelowRoot.load() } });
	});
}
