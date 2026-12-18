// Keeps decals in the engine's draw order and gives each one an ordinal. Scene lane.
// Keys come from the scene mirror's parent chains, so no frame lists are needed.

#include "Features/DrawcallLimitFix/Features/Decals/DecalOrder.h"
#include "Features/DrawcallLimitFix/Features/Decals/Decals.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <span>

namespace DCLF::Features::Decals
{
	namespace
	{
		// Exact RTTI match, because the decal node's OnVisible is what matters, not its base class.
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

		// The visit path from the scene root down. Within one reference this matches the engine's registration order exactly.
		bool SceneKeyOf(const Api::CoordinatorComponentContext& a_context, const void* a_geometry, OrderKey& a_out)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedNode{ RE::BSOrderedNode::Ni_RTTI };
			a_out = {};
			for (const void* key = a_geometry; key;) {
				const auto record = a_context.MirroredNodeOf(key);
				if (!record.known)
					return false;
				if (!record.parent)
					break;
				const auto parent = a_context.MirroredNodeOf(record.parent);
				if (!parent.known)
					return false;
				if (parent.rtti == orderedNode.get())
					a_out.ordered = true;
				const std::uint32_t at = VisitIndex(parent, key);
				if (at == ~0u)
					return false;
				a_out.path.push_back(at);
				key = record.parent;
			}
			std::reverse(a_out.path.begin(), a_out.path.end());
			return true;
		}
	}

	namespace
	{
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
		// Within a chain, a later registration draws earlier because RegisterPass prepends. The object id breaks ties.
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

		bool KeyedDecal(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_object, std::uint64_t a_chain, OrderedDecal& a_out)
		{
			const auto* geometry = a_context.ObjectGeometry(a_object);
			if (!geometry)
				return false;
			a_out = { a_chain, {}, a_object, DecalNodeOf(a_context, geometry) };
			SceneKeyOf(a_context, geometry, a_out.key);
			return true;
		}

		std::vector<OrderedDecal> WholeDecalOrder(const Api::CoordinatorComponentContext& a_context,
			const ankerl::unordered_dense::map<std::uint32_t, std::uint64_t>& a_members)
		{
			std::vector<OrderedDecal> ordered;
			ordered.reserve(a_members.size());
			for (const auto& [object, chain] : a_members)
				if (OrderedDecal entry; KeyedDecal(a_context, object, chain, entry))
					ordered.push_back(std::move(entry));
			std::sort(ordered.begin(), ordered.end(), DrawnBefore);
			return ordered;
		}

		// Re-keys the changed decals. Every kept decal under the same decal node is re-keyed too, since their array places shift together.
		void RekeyChanged(DecalOrder& a_order, const Api::CoordinatorComponentContext& a_context)
		{
			auto& kept = a_order.kept;
			auto& decalsChanged = a_order.decalsChanged;
			const auto& memberDecals = a_order.memberDecals;
			auto keyed = [&](std::uint32_t a_object, std::uint64_t a_chain, OrderedDecal& a_out) { return KeyedDecal(a_context, a_object, a_chain, a_out); };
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
				// A skinned decal with several partitions takes one slot per partition.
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
			// The engine draws a decal chain in reverse registration order. A decal's key is taken when it joins,
			// and a change re-keys only the decals it names.
			auto& order = a_context.State<DecalOrder>();
			if (!order.decalsRebuild && order.decalsChanged.empty())
				return;
			const auto ordinals = a_context.SizedRangeOrdinals();

			if (order.decalsRebuild)
				order.kept = WholeDecalOrder(a_context, order.memberDecals);
			else if (!order.decalsChanged.empty())
				RekeyChanged(order, a_context);
			order.decalsChanged.clear();
			order.decalsRebuild = false;
			CountOrdinals(order, a_context, ordinals);
		}

		std::shared_ptr<void> MakeOrder() { return std::make_shared<DecalOrder>(); }

		void ClearMembers(const Api::CoordinatorComponentContext& a_context)
		{
			auto& order = a_context.State<DecalOrder>();
			order.memberDecals.clear();
			order.decalsChanged.clear();
			order.decalsRebuild = true;
		}

		void LeaveMember(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& order = a_context.State<DecalOrder>();
			if (order.memberDecals.erase(a_slot))
				order.decalsChanged.push_back(a_slot);
		}

		void JoinMember(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot, const Api::AccumulatedPatch& a_patch)
		{
			if (!a_patch.chain)
				return;
			auto& order = a_context.State<DecalOrder>();
			++order.candidates[static_cast<std::uint32_t>(a_patch.chain >> 60) - 1];
			order.memberDecals[a_slot] = a_patch.chain;
			order.decalsChanged.push_back(a_slot);
		}

		void WalkBegun(const Api::CoordinatorComponentContext& a_context)
		{
			a_context.State<DecalOrder>().candidates = {};
		}

		void Rewritten(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot, const Api::SlotRewrite& a_rewrite)
		{
			auto& order = a_context.State<DecalOrder>();
			// A rewritten decal may have moved in the scene graph.
			if (a_rewrite.written && order.memberDecals.contains(a_slot))
				order.decalsChanged.push_back(a_slot);
			// A blood decal's slot count follows its partitions.
			using Context = Api::CoordinatorComponentContext;
			if (Context::RangeSpanOf(a_rewrite.partitionsBefore) != Context::RangeSpanOf(a_rewrite.partitionsNow))
				order.decalsChanged.push_back(a_slot);
		}
	}

	void CandidateLines(const Api::CoordinatorComponentContext& a_context, std::string& a_text)
	{
		const auto& decals = a_context.State<DecalOrder>().candidates;
		if (decals[0] || decals[1] || decals[2])
			a_text += fmt::format("[DCLF] decals (the last pass): {} candidates ({} in the opaque group, {} multi-index layers, {} in the blended group)",
				decals[0] + decals[1] + decals[2], decals[0], decals[2], decals[1]);
	}

	Api::CoordinatorComponentId RegisterOrder(Api::InstallContext& a_context)
	{
		return a_context.RegisterCoordinatorComponent({ .name = "decal-order",
			.make = &MakeOrder,
			.residency = { .left = &LeaveMember },
			.accumulate = { .patched = &JoinMember, .joinsDone = &OrderDecals },
			.walk = { .begun = &WalkBegun, .rewritten = &Rewritten },
			.retirement = { .reset = &ClearMembers } });
	}
}
