// Keeps decals in the engine's draw order. Keys come from the scene mirror's parent chains. Scene lane.

#include "Features/DrawcallLimitFix/Features/Decals/DecalOrder.h"
#include "Features/DrawcallLimitFix/Features/Decals/Decals.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"

#include <span>

namespace DCLF::Features::Decals
{
	namespace
	{
		// Exact, because the decal node's OnVisible is what matters, not its base class.
		bool IsDecalNode(const Api::MirroredNode& a_node)
		{
			return a_node.rtti == DecalNodeRtti();
		}

		// A decal node visits its decals last to first. Other nodes visit children by slot.
		std::uint32_t VisitIndex(const Api::MirroredNode& a_parent, const void* a_child)
		{
			if (IsDecalNode(a_parent)) {
				const auto& decals = a_parent.captured;
				for (std::uint32_t j = 0; j < decals.size(); ++j)
					if (decals[j] && decals[j] == a_child)
						return static_cast<std::uint32_t>(decals.size()) - 1 - j;
				return ~0u;
			}
			for (std::uint32_t i = 0; i < a_parent.children.size(); ++i)
				if (a_parent.children[i] == a_child)
					return i;
			return ~0u;
		}

		// The visit path from the scene root down, or false when the mirror lacks a node on it. Within one reference it is the engine's registration order.
		bool SceneKeyOf(const Api::CoordinatorComponentContext& a_context, const void* a_geometry, OrderKey& a_out)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedNode{ RE::BSOrderedNode::Ni_RTTI };
			a_out = {};
			for (const void* key = a_geometry; key;) {
				const auto record = a_context.MirroredNodeOf(key);
				if (record.known && !record.parent)
					break;
				const auto parent = record.known ? a_context.MirroredNodeOf(record.parent) : Api::MirroredNode{};
				const std::uint32_t at = parent.known ? VisitIndex(parent, key) : ~0u;
				if (at == ~0u) {
					a_out = {};
					return false;
				}
				if (parent.rtti == orderedNode.get())
					a_out.ordered = true;
				a_out.path.push_back(at);
				key = record.parent;
			}
			std::reverse(a_out.path.begin(), a_out.path.end());
			return true;
		}

		const RE::NiAVObject* DecalNodeOf(const Api::CoordinatorComponentContext& a_context, const void* a_object)
		{
			const auto record = a_object ? a_context.MirroredNodeOf(a_object) : Api::MirroredNode{};
			for (const void* key = record.parent; key;) {
				const auto node = a_context.MirroredNodeOf(key);
				if (!node.known)
					return nullptr;
				if (IsDecalNode(node))
					return static_cast<const RE::NiAVObject*>(key);
				key = node.parent;
			}
			return nullptr;
		}
		// A later registration draws earlier, because RegisterPass prepends. The object id breaks ties.
		bool DrawnBefore(const OrderedDecal& a_a, const OrderedDecal& a_b)
		{
			if (a_a.chain != a_b.chain)
				return a_a.chain < a_b.chain;
			if (Before(a_b.key, a_a.key))
				return true;
			if (Before(a_a.key, a_b.key))
				return false;
			return a_a.object < a_b.object;
		}

		bool KeyedDecal(DecalOrder& a_order, const Api::CoordinatorComponentContext& a_context, std::uint32_t a_object, std::uint64_t a_chain, OrderedDecal& a_out)
		{
			const auto* geometry = a_context.ObjectGeometry(a_object);
			if (!geometry)
				return false;
			a_out = { a_chain, {}, a_object, DecalNodeOf(a_context, geometry) };
			if (!SceneKeyOf(a_context, geometry, a_out.key))
				a_order.unplaced.push_back(a_object);
			return true;
		}

		// Also every kept decal under the same decal node, since their places shift together.
		void RekeyChanged(DecalOrder& a_order, const Api::CoordinatorComponentContext& a_context)
		{
			auto& kept = a_order.kept;
			auto& decalsChanged = a_order.decalsChanged;
			const auto& memberDecals = a_order.memberDecals;
			auto keyed = [&](std::uint32_t a_object, std::uint64_t a_chain, OrderedDecal& a_out) { return KeyedDecal(a_order, a_context, a_object, a_chain, a_out); };
			decalsChanged.insert(decalsChanged.end(), a_order.unplaced.begin(), a_order.unplaced.end());
			a_order.unplaced.clear();
			std::sort(decalsChanged.begin(), decalsChanged.end());
			decalsChanged.erase(std::unique(decalsChanged.begin(), decalsChanged.end()), decalsChanged.end());
			auto isChanged = [&](std::uint32_t a_object) { return std::binary_search(decalsChanged.begin(), decalsChanged.end(), a_object); };
			ankerl::unordered_dense::set<const RE::NiAVObject*> touched;
			for (const auto& entry : kept)
				if (entry.decalNode && isChanged(entry.object))
					touched.insert(entry.decalNode);
			std::vector<OrderedDecal> joined;
			for (const std::uint32_t object : decalsChanged)
				if (const auto it = memberDecals.find(object); it != memberDecals.end())
					if (OrderedDecal entry; keyed(object, it->second, entry)) {
						if (entry.decalNode)
							touched.insert(entry.decalNode);
						joined.push_back(std::move(entry));
					}
			std::vector<std::uint32_t> rekeyed;
			std::erase_if(kept, [&](const OrderedDecal& a_entry) {
				if (isChanged(a_entry.object))
					return true;
				if (!a_entry.decalNode || !touched.contains(a_entry.decalNode))
					return false;
				rekeyed.push_back(a_entry.object);
				return true;
			});
			for (const std::uint32_t object : rekeyed)
				if (const auto it = memberDecals.find(object); it != memberDecals.end())
					if (OrderedDecal entry; keyed(object, it->second, entry))
						joined.push_back(std::move(entry));
			std::sort(joined.begin(), joined.end(), DrawnBefore);
			const std::size_t middle = kept.size();
			kept.insert(kept.end(), std::make_move_iterator(joined.begin()), std::make_move_iterator(joined.end()));
			std::inplace_merge(kept.begin(), kept.begin() + middle, kept.end(), DrawnBefore);
		}

		void CountOrdinals(DecalOrder& a_order, const Api::CoordinatorComponentContext& a_context, std::span<std::uint32_t> a_ordinals)
		{
			auto& decalOrdered = a_order.decalOrdered;
			const auto rangeCount = a_context.RangeCounts();
			std::vector<std::pair<std::uint32_t, std::uint32_t>> before;
			before.reserve(decalOrdered.size());
			for (const std::uint32_t o : decalOrdered)
				if (o < a_ordinals.size()) {
					before.emplace_back(o, a_ordinals[o]);
					a_ordinals[o] = ~0u;
				}
			decalOrdered.clear();
			std::fill(rangeCount.begin(), rangeCount.end(), 0u);
			ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> previous(before.begin(), before.end());
			for (const auto& entry : a_order.kept) {
				const std::uint32_t group = static_cast<std::uint32_t>(entry.chain >> 60) - 1;
				// A decal takes a slot per range it draws.
				const std::uint32_t ordinal = rangeCount[group];
				rangeCount[group] += a_context.RangeSpan(entry.object);
				a_ordinals[entry.object] = ordinal;
				decalOrdered.push_back(entry.object);
				const auto it = previous.find(entry.object);
				if (it == previous.end() || it->second != ordinal)
					a_context.NoteRangeOrdinalChanged(entry.object);
				if (it != previous.end())
					previous.erase(it);
			}
			for (const auto& [object, ordinal] : previous)
				if (ordinal != ~0u && object < a_context.ObjectSlots())
					a_context.NoteRangeOrdinalChanged(object);
		}

		void OrderDecals(const Api::CoordinatorComponentContext& a_context)
		{
			auto& order = a_context.State<DecalOrder>();
			if (order.decalsChanged.empty())
				return;
			const auto ordinals = a_context.SizedRangeOrdinals();
			RekeyChanged(order, a_context);
			order.decalsChanged.clear();
			CountOrdinals(order, a_context, ordinals);
		}

		std::shared_ptr<void> MakeOrder() { return std::make_shared<DecalOrder>(); }

		// The tables' ordinals and counts go in the same reset (Coordinator::ResetSlotTables).
		void Reset(const Api::CoordinatorComponentContext& a_context) { a_context.State<DecalOrder>() = {}; }

		void LeaveMember(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& order = a_context.State<DecalOrder>();
			if (order.memberDecals.erase(a_slot))
				order.decalsChanged.push_back(a_slot);
		}

		void JoinMember(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot, const Api::AccumulatedPatch& a_patch)
		{
			if (!a_patch.chain)
				return LeaveMember(a_context, a_slot);
			auto& order = a_context.State<DecalOrder>();
			order.memberDecals[a_slot] = a_patch.chain;
			order.decalsChanged.push_back(a_slot);
		}

		void Rewritten(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot, const Api::SlotRewrite& a_rewrite)
		{
			auto& order = a_context.State<DecalOrder>();
			// It may have moved in the scene graph, or have other ranges now, which its slot count follows.
			if (a_rewrite.written && order.memberDecals.contains(a_slot))
				order.decalsChanged.push_back(a_slot);
		}
	}

	void UnplacedLines(const Api::CoordinatorComponentContext& a_context, std::string& a_text)
	{
		const auto& order = a_context.State<DecalOrder>();
		if (!order.unplaced.empty())
			a_text += fmt::format("[DCLF] decals: {} of {} without a place in the scene\n", order.unplaced.size(), order.memberDecals.size());
	}

	Api::CoordinatorComponentId RegisterOrder(Api::InstallContext& a_context)
	{
		return a_context.RegisterCoordinatorComponent({ .name = "decal-order",
			.make = &MakeOrder,
			.residency = { .left = &LeaveMember },
			.accumulate = { .patched = &JoinMember, .joinsDone = &OrderDecals },
			.walk = { .rewritten = &Rewritten },
			.retirement = { .reset = &Reset } });
	}
}
