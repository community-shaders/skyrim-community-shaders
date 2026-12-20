#include "BipedRootLifetimeFix.h"
#include "Snapshot/Holders.h"

#include "Testing/Testing.h"

#include <atomic>
#include <mutex>
#include <unordered_map>

namespace
{
	/** @brief What a queued biped's destructor may read of its actor's 3D. The same node twice when no fade node is above the skeleton root. */
	struct Pin
	{
		RE::NiPointer<RE::NiAVObject> root3D;
		RE::NiPointer<RE::NiNode> skeletonRoot;
	};

	/** @brief The pins of the bipeds in the GarbageCollector's queue, each held until its biped's destructor. */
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

	[[maybe_unused]] const bool g_bipedPinHolders = ::Snapshot::Holders::Register({ .name = "BipedRootLifetimeFix.Pins", .bound = ::Snapshot::Holders::Bound::Record,
		.side = ::Snapshot::Holders::Side::Any,
		.count = [] {
			auto& pins = GetPins();
			std::scoped_lock lock(pins.lock);
			return ::Snapshot::Holders::Count{ .items = pins.bipeds.size() };
		},
		.holds = "a queued biped's 3D root and skeleton root, held until the biped's destructor" });

	std::atomic<std::uint64_t> g_queued{ 0 };         // bipeds whose 3D was pinned on entering the queue
	std::atomic<std::uint64_t> g_noFadeNode{ 0 };     // of those, ones with no fade node above the skeleton root: the skeleton root was pinned
	std::atomic<std::uint64_t> g_lastReference{ 0 };  // destructors that ran while the pin was the 3D root's only reference
	std::atomic<std::uint64_t> g_detached{ 0 };       // of those, ones whose skeleton root was no longer under the 3D root
	std::atomic<std::uint64_t> g_weaponLookups{ 0 };  // of the last references, ones with an attached weapon, whose removal looks its bone up on the skeleton root
	std::atomic<std::uint64_t> g_fadeNodeReads{ 0 };  // of the last references, ones with a skinned weapon whose shader names the 3D root, which the decal removal reads
	std::atomic<std::uint64_t> g_heldBelowRoot{ 0 };  // of the last references, ones where a node between the weapon and the 3D root had another holder
	constexpr std::uint64_t kLoggedHolds = 4;

	std::uint32_t References(const RE::NiRefObject* a_object)
	{
		return reinterpret_cast<const volatile std::uint32_t*>(reinterpret_cast<const std::byte*>(a_object) + 0x8)[0];
	}

	/**
	 * @brief The actor's 3D root for a biped: the nearest fade node at or above its skeleton root, or the skeleton root when there
	 * is none. The walk stops there because the 3D may still be attached to its cell.
	 */
	RE::NiAVObject* Root3D(RE::NiNode* a_skeletonRoot)
	{
		for (RE::NiAVObject* node = a_skeletonRoot; node; node = node->parent)
			if (node->AsFadeNode())
				return node;
		return a_skeletonRoot;
	}

	/** @brief True when a skinned geometry under a_object has a shader property whose fade node is a_root: what RemoveDecals follows. */
	bool ReadsFadeNode(RE::NiAVObject* a_object, const RE::NiAVObject* a_root)
	{
		if (!a_object)
			return false;
		if (auto* geometry = a_object->AsGeometry()) {
			const auto& runtime = geometry->GetGeometryRuntimeData();
			const auto* shader = runtime.shaderProperty.get();
			return runtime.skinInstance && shader && shader->fadeNode == a_root;  // lifetime-ok: compared, not followed
		}
		if (auto* node = a_object->AsNode())
			for (auto& child : node->GetChildren())
				if (ReadsFadeNode(child.get(), a_root))
					return true;
		return false;
	}

	/**
	 * @brief Counts a destructor whose 3D root only the pin kept alive, and what the part removal would have read in it. A node on
	 * the weapon's parent chain with a reference besides its parent's would have outlived the root without the pin. Both
	 * roots are alive here (pinned), so the parent chains up to them are intact.
	 */
	void CountLastReference(const RE::BipedAnim& a_biped, const Pin& a_pin)
	{
		const auto* root = a_pin.root3D.get();
		const auto* skeleton = a_pin.skeletonRoot.get();
		g_lastReference.fetch_add(1, std::memory_order_relaxed);
		const RE::NiAVObject* top = skeleton;
		while (top != root && top->parent)
			top = top->parent;
		g_detached.fetch_add(top != root, std::memory_order_relaxed);
		bool weapon = false, fadeNode = false, held = false;
		const auto check = [&](const RE::BIPOBJECT& a_object) {
			auto* clone = a_object.partClone.get();
			if (!a_object.item || !a_object.item->IsWeapon() || !clone || !clone->parent)
				return;
			weapon = true;
			fadeNode = fadeNode || ReadsFadeNode(clone, root);
			for (const RE::NiAVObject* node = clone->parent; !held && node && node != root; node = node->parent) {
				const std::uint32_t expected = (node->parent ? 1u : 0u) + (node == skeleton ? 1u : 0u);
				if (References(node) > expected) {
					held = true;
					if (g_heldBelowRoot.load(std::memory_order_relaxed) < kLoggedHolds)
						logger::info("[Engine Fixes] Biped Root Lifetime: a biped outlived its root's other references; '{}' under it has {} references (weapon '{}')",
							node->name.c_str(), References(node), clone->name.c_str());
				}
			}
		};
		for (const auto& object : a_biped.objects)
			check(object);
		for (const auto& object : a_biped.bufferedObjects)
			check(object);
		g_weaponLookups.fetch_add(weapon, std::memory_order_relaxed);
		g_fadeNodeReads.fetch_add(fadeNode, std::memory_order_relaxed);
		g_heldBelowRoot.fetch_add(held, std::memory_order_relaxed);
	}

	/** @brief GarbageCollector's biped queue add (SE 35497 / AE 36464), from Character::SetBiped. Takes the slot's biped. */
	struct QueueBiped
	{
		static void thunk(void* a_collector, RE::BSTSmartPointer<RE::BipedAnim>* a_biped)
		{
			if (auto* biped = a_biped ? a_biped->get() : nullptr; biped && biped->root) {
				// Before the call: the add may destroy the biped at once (a thread that does not defer), and the destructor drops the
				// pin. Set3D still holds the 3D here, so the walk up from the skeleton root is safe.
				Pin pin{ RE::NiPointer<RE::NiAVObject>(Root3D(biped->root)), RE::NiPointer<RE::NiNode>(biped->root) };
				g_queued.fetch_add(1, std::memory_order_relaxed);
				if (!pin.root3D->AsFadeNode())
					g_noFadeNode.fetch_add(1, std::memory_order_relaxed);
				auto& pins = GetPins();
				std::scoped_lock lock(pins.lock);
				pins.bipeds.insert_or_assign(biped, std::move(pin));
			}
			func(a_collector, a_biped);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief BipedAnim::Dtor (SE 15491 / AE 15656): removes the parts, then the pins on its 3D go. */
	struct DestroyBiped
	{
		static void thunk(RE::BipedAnim* a_biped)
		{
			Pin pin;
			{
				auto& pins = GetPins();
				std::scoped_lock lock(pins.lock);
				if (const auto found = pins.bipeds.find(a_biped); found != pins.bipeds.end()) {
					pin = std::move(found->second);
					pins.bipeds.erase(found);
				}
			}
			if (pin.root3D && References(pin.root3D.get()) == (pin.root3D.get() == pin.skeletonRoot.get() ? 2u : 1u))
				CountLastReference(*a_biped, pin);
			func(a_biped);
			// The pins' release can run the 3D's destructor here, outside the lock, as the Garbage job's NiObject queue would.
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
		::Testing::SetReport("biped_root_lifetime", { { "queued", g_queued.load() }, { "no_fade_node", g_noFadeNode.load() }, { "last_reference", g_lastReference.load() }, { "skeleton_detached", g_detached.load() },
														{ "weapon_lookups", g_weaponLookups.load() }, { "fade_node_reads", g_fadeNodeReads.load() }, { "held_below_root", g_heldBelowRoot.load() } });
	});
}
