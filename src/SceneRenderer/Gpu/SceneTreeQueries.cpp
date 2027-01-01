#include "SceneRenderer/Gpu/SceneTreeQueries.h"
#include "SceneRenderer/Gpu/SceneTreeLane.h"

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Walkers.h"

#include <ankerl/unordered_dense.h>

namespace SceneRenderer::ScenePublish
{
	namespace
	{
		// Every attach whose objects the main thread had adopted at its last cut is numbered below it.
		std::atomic<std::uint64_t> g_cutNumber{ 0 };
		// Answers about gates that had to wait for the lane (GatesVersion).
		std::atomic<std::uint64_t> g_gatesPending{ 0 };
	}

	void NoteCut(std::uint64_t a_number) { g_cutNumber.store(a_number, std::memory_order_release); }

	bool MainOwner(const void* a_reference, RE::FormType a_type)
	{
		static const void* const player = RE::PlayerCharacter::GetSingleton();
		return a_reference == player || (a_type >= RE::FormType::ProjectileMissile && a_type <= RE::FormType::ProjectileBarrier);
	}

	ChainState ChainFactsOf(const void* a_object, ChainFacts& a_out)
	{
		a_out = {};
		if (!a_object)
			return ChainState::Unknown;
		const auto tree = TreeLane::Read();
		const auto* entry = tree ? tree->Find(a_object) : nullptr;
		if (!entry)
			return ChainState::Unknown;
		const auto owner = tree->OwnerOf(*entry);
		a_out.owner = owner.reference;
		a_out.ownerType = static_cast<RE::FormType>(owner.formType);
		a_out.ownerID = owner.formID;
		std::vector<const void*> above;
		const void* ordered = nullptr;
		a_out.keys.push_back(a_object);
		if (entry->reference)
			a_out.keys.push_back(entry->reference);
		const bool world = tree->Above(*entry, ~std::size_t{ 0 }, [&](const auto& a_node) {
			above.push_back(a_node.key);
			if (a_node.reference)
				a_out.keys.push_back(a_node.reference);
			if (!ordered && (a_node.kind & SceneCapture::kKindOrdered))
				ordered = a_node.key;
		});
		if (!world) {
			a_out.keys.assign(1, a_object);
			if (a_out.owner)
				a_out.keys.push_back(a_out.owner);
			return ChainState::OutOfWorld;
		}
		// Without a reference, its writers publish it under the nodes above it.
		if (a_out.keys.size() == 1)
			a_out.keys.insert(a_out.keys.end(), above.begin(), above.end());
		if (ordered)
			a_out.keys.push_back(ordered);
		std::ranges::sort(a_out.keys);
		a_out.keys.erase(std::ranges::unique(a_out.keys).begin(), a_out.keys.end());
		return ChainState::Known;
	}

	std::string NamesOf(const void* a_object, std::size_t a_most)
	{
		// While this version is read, the tree holds what it has in the world.
		const auto tree = TreeLane::Read();
		const auto* entry = tree ? tree->Find(a_object) : nullptr;
		std::string out;
		if (!entry || !a_most || !tree->InWorld(*entry))
			return out;
		const auto add = [&](const auto& a_entry) {
			// One that only a link named so far isn't held yet.
			const char* name = a_entry.list ? static_cast<const RE::NiAVObject*>(a_entry.key)->name.c_str() : "?";  // lifetime-ok: held, see above
			out += fmt::format("{}'{}'", out.empty() ? "" : " < ", name ? name : "");
		};
		add(*entry);
		(void)tree->Above(*entry, a_most - 1, add);
		return out;
	}

	ChainState OnChainOf(const void* a_geometry, const void* a_node, bool& a_under)
	{
		a_under = false;
		if (!a_geometry)
			return ChainState::Unknown;
		const auto tree = TreeLane::Read();
		const auto* entry = tree ? tree->Find(a_geometry) : nullptr;
		if (!entry)
			return ChainState::Unknown;
		bool under = a_geometry == a_node;
		if (!tree->Above(*entry, ~std::size_t{ 0 }, [&](const auto& a_above) { under |= a_above.key == a_node; }))
			return ChainState::OutOfWorld;
		a_under = under;
		return ChainState::Known;
	}

	std::uint64_t GatesVersion()
	{
		// An answer that had to wait for the lane is to be asked for again too.
		const auto pending = g_gatesPending.load(std::memory_order_relaxed);
		const auto tree = TreeLane::Read();
		return (tree ? tree->gates : 0) + pending;
	}

	std::optional<GateNode::Kind> GateKindOf(const RE::NiAVObject& a_node)
	{
		static const std::uintptr_t room = RE::VTABLE_BSMultiBoundRoom[0].address();
		static const std::uintptr_t shared = RE::VTABLE_BSPortalSharedNode[0].address();
		static const std::uintptr_t multiBound = RE::VTABLE_BSMultiBoundNode[0].address();
		return Engine::VtableIs(&a_node, shared)     ? std::optional(GateNode::Kind::Shared) :
		       Engine::VtableIs(&a_node, room)       ? std::optional(GateNode::Kind::Room) :
		       Engine::VtableIs(&a_node, multiBound) ? std::optional(GateNode::Kind::MultiBound) :
		                                               std::nullopt;
	}

	ChainState GateFactsOf(const void* a_object, GateFacts& a_out)
	{
		a_out.gates.clear();
		if (!a_object)
			return ChainState::Unknown;
		// Before the version: whoever finds the last cut applied finds its objects in the version read after.
		const bool applied = TreeLane::Applied() >= g_cutNumber.load(std::memory_order_acquire);
		const auto tree = TreeLane::Read();
		const auto* entry = tree ? tree->Find(a_object) : nullptr;
		if (!entry) {
			if (applied)
				return ChainState::Unknown;
			g_gatesPending.fetch_add(1, std::memory_order_relaxed);
			return ChainState::Pending;
		}
		const auto take = [&](const auto& a_node) {
			if (a_node.gate)
				a_out.gates.push_back({ a_node.key, static_cast<GateNode::Kind>(a_node.gate - 1), a_node.cullingMode });
		};
		take(*entry);
		if (!tree->Above(*entry, Engine::kMaxParentDepth, take)) {
			a_out.gates.clear();
			return ChainState::OutOfWorld;
		}
		return ChainState::Known;
	}

	void NearestGatesOf(std::span<const void* const> a_objects, std::uint32_t (*a_test)(const void* a_context, const void* a_node), const void* a_context,
		std::span<NearestGate> a_out)
	{
		// From an entry up, itself included: the nearest hit, the farthest node, the steps to the top and whether the top is in the world.
		struct Above
		{
			const void* last = nullptr;
			std::uint32_t hit = kNoGateHit;
			std::uint32_t steps = 0;
			bool world = false;
		};
		thread_local ankerl::unordered_dense::map<std::uint32_t, Above> memo;
		thread_local std::vector<std::uint32_t> walk;
		memo.clear();
		const bool applied = TreeLane::Applied() >= g_cutNumber.load(std::memory_order_acquire);
		const auto tree = TreeLane::Read();
		const auto testOf = [&](const auto& a_entry) { return a_entry.gate ? a_test(a_context, a_entry.key) : kNoGateHit; };
		const auto aboveOf = [&](std::uint32_t a_at) {
			walk.clear();
			for (auto at = a_at; at != kNoEntry && !memo.contains(at); at = tree->entries[at].parent)
				walk.push_back(at);
			for (auto it = walk.rbegin(); it != walk.rend(); ++it) {
				const auto& entry = tree->entries[*it];
				const std::uint32_t own = entry.world ? kNoGateHit : testOf(entry);
				Above above;
				if (entry.parent == kNoEntry) {
					above = { entry.world ? nullptr : entry.key, own, 0, entry.world };
				} else {
					const Above up = memo.find(entry.parent)->second;
					above = { up.last ? up.last : (entry.world ? nullptr : entry.key), own != kNoGateHit ? own : up.hit, up.steps + 1, up.world };
				}
				memo.emplace(*it, above);
			}
			return memo.find(a_at)->second;
		};
		std::uint64_t pending = 0;
		for (std::size_t i = 0; i < a_objects.size(); ++i) {
			const void* object = a_objects[i];
			auto& out = a_out[i];
			out = { ChainState::Unknown, kNoGateHit, object };
			const auto* entry = object && tree ? tree->Find(object) : nullptr;
			if (!entry) {
				if (object && !applied) {
					out.state = ChainState::Pending;
					++pending;
				}
				continue;
			}
			// The object itself is always on its chain, in the world or not.
			const std::uint32_t own = testOf(*entry);
			out.hit = own;
			bool world = entry->world;
			if (entry->parent != kNoEntry) {
				const Above up = aboveOf(entry->parent);  // lifetime-ok: a tree entry's index
				world = up.world;
				if (up.steps + 1 > Engine::kMaxParentDepth) {
					// Cut short of the top: walk it as GateFactsOf does.
					world = tree->Above(*entry, Engine::kMaxParentDepth, [&](const auto& a_node) {
						if (out.hit == kNoGateHit)
							out.hit = testOf(a_node);
						out.top = a_node.key;
					});
				} else if (world) {
					if (own == kNoGateHit)
						out.hit = up.hit;
					if (up.last)
						out.top = up.last;
				}
			}
			if (!world) {
				out = { ChainState::OutOfWorld, own, object };
				continue;
			}
			out.state = ChainState::Known;
		}
		if (pending)
			g_gatesPending.fetch_add(pending, std::memory_order_relaxed);
	}
}
