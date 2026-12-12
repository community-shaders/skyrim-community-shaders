#pragma once

#include "Features/DrawcallLimitFix/Core/Engine/Capture/NodeKinds.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndex.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <vector>

/**
* An in-world attach's seed of the scene index, from the attach's capture. PrepareAttach makes what the capture alone decides and reads no
* engine memory. InstallAttach does the rest in the attach hook: it reads the engine through its caller and puts both in the index.
*
* Which values come from where follows from how the index hears of their later writes:
* - Who hangs under whom, and what follows from it (a structure's chain, references, gate nodes, sort nodes and ordinals), changes only by a
*   child edit. Each edit has a number, the index keeps the newest, so the capture's values may be older than their install.
* - Everything in a Records entry is kept current by its writers' hooks, and a hook finds nothing to write when the entry does not exist yet.
*   A value read before its entry exists can therefore miss a write for good. These values are read live once the entry exists, or read
*   again after it was made, and never come from the capture: a node's bound and fade values, a property's flags, fade node, material
*   alpha and shading inputs, an alpha property's flags, and which properties a geometry names.
* - A gate's culling mode and shape have no writer hook. They are read at the install, the last moment the attach has.
*/
namespace DCLF::ScenePublish
{
	/** @brief What an attach's capture says about the geometries under its root, with the part of each chain above the root still missing. */
	template <class Types>
	struct PreparedAttach
	{
		using Index = SceneIndex<Types>;
		using Structure = typename Index::Structure;

		struct Geometry
		{
			Structure structure;  // up to the root, the root included
			// FrameValues' listed root as far as the subtree decides it (ListedRootOf), null for none.
			const void* listedRoot = nullptr;
			// The nodes above the root decide more: the root's reference may go on there, or a geometry without one has no multibound node yet.
			bool listedAbove = false;
		};
		const void* root = nullptr;
		const void* rootReference = nullptr;    // its user data
		std::size_t maxDepth = 0;               // the most parents a chain keeps
		std::vector<const void*> objects;       // the whole subtree
		std::vector<const void*> geometryKeys;  // by geometry
		std::vector<Geometry> geometries;
		std::vector<typename Index::SortRange> sortNodes;  // the ordered and fade nodes in the subtree
		std::vector<const void*> gates;                    // the nodes whose gate the install reads. A structure's GateAt::at names its place in the chain.
	};

	/** @brief What an install reads of one node above the attached root. */
	template <class Types>
	struct AboveNode
	{
		const void* node = nullptr;
		const void* reference = nullptr;  // its user data
		bool owned = false;               // the reference counts for a structure: the node is attached
		bool mainOwned = false;           // the main thread writes what the reference owns
		typename Types::FormType formType{};
		typename Types::FormID formID{};
		bool ordered = false, fade = false, multiBound = false;
		std::optional<typename SceneIndex<Types>::GateAt> gate;
	};

	/**
	* @brief a_nodes is a capture's node list: the root first, then its subtree depth first, with a node's children in descending slot order
	* (Engine::ForEachLive). a_multiBound is BSMultiBoundNode's RTTI. a_mainOwned(reference, form type) is whether the main thread writes
	* what the reference owns. None when the list is not such a walk or is too deep: the caller then walks the live graph.
	*/
	template <class Types, class Nodes, class MainOwned>
	std::optional<PreparedAttach<Types>> PrepareAttach(const Nodes& a_nodes, const void* a_multiBound, std::size_t a_maxDepth, MainOwned&& a_mainOwned)
	{
		using Out = PreparedAttach<Types>;
		using FormType = typename Types::FormType;
		using FormID = typename Types::FormID;
		if (std::empty(a_nodes))
			return std::nullopt;
		constexpr std::uint32_t kNone = ~std::uint32_t{ 0 };
		struct Level
		{
			const typename Nodes::value_type* record;
			std::uint32_t sort;  // its index in sortNodes
		};
		Out out;
		out.root = a_nodes.front().key;
		out.rootReference = a_nodes.front().userData;
		out.maxDepth = a_maxDepth;
		out.objects.reserve(a_nodes.size());
		std::size_t count = 0;
		for (const auto& record : a_nodes)
			count += (record.kind & SceneCapture::kKindGeometry) != 0;
		out.geometries.reserve(count);
		out.geometryKeys.reserve(count);
		std::vector<Level> levels;  // the nodes the walk is in, the root first
		const auto leave = [&] {
			if (const auto sort = levels.back().sort; sort != kNone)
				out.sortNodes[sort].last = static_cast<std::uint32_t>(out.geometries.size());
			levels.pop_back();
		};
		for (const auto& record : a_nodes) {
			if (!out.objects.empty()) {
				while (!levels.empty() && levels.back().record->key != record.parent)
					leave();
				if (levels.empty() || levels.size() >= a_maxDepth)
					return std::nullopt;
			}
			out.objects.push_back(record.key);
			if (!(record.kind & SceneCapture::kKindGeometry)) {
				const bool sorts = (record.kind & (SceneCapture::kKindOrdered | SceneCapture::kKindFadeNode)) != 0;
				levels.push_back({ &record, sorts ? static_cast<std::uint32_t>(out.sortNodes.size()) : kNone });
				if (sorts)
					out.sortNodes.push_back({ record.key, static_cast<std::uint32_t>(out.geometries.size()), 0 });
				if (record.gate)
					out.gates.push_back(record.key);
				continue;
			}
			out.geometryKeys.push_back(record.key);
			auto& geometry = out.geometries.emplace_back();
			auto& structure = geometry.structure;
			constexpr std::size_t kAbove = 8;  // a root's usual depth in the world
			structure.chain.reserve(levels.size() + kAbove);
			const auto own = [&](const auto& a_record) {
				// As Engine::Lifetime::ReferenceOf: a node with no parent answers to no reference.
				if (!a_record.userData || !a_record.parent)
					return;
				const auto type = static_cast<FormType>(a_record.formType);
				const auto id = static_cast<FormID>(a_record.formID);
				if (structure.owners.empty()) {
					structure.ownerType = type;
					structure.ownerID = id;
					structure.mainOwned = a_mainOwned(a_record.userData, type);
				}
				structure.owners.push_back(a_record.userData);
				structure.ownerForms.push_back({ type, id });
				structure.ownersAt.push_back(static_cast<std::uint16_t>(structure.chain.size()));
			};
			own(record);
			const void* multiBound = nullptr;
			const void* top = record.key;  // the topmost node of the geometry's reference without a break
			bool same = true;
			for (auto level = levels.rbegin(); level != levels.rend(); ++level) {
				const auto& node = *level->record;
				structure.chain.push_back(node.key);
				if (node.gate)
					structure.gates.push_back({ static_cast<std::uint16_t>(structure.chain.size() - 1), static_cast<typename Types::GateKind>(node.gate - 1) });
				// The ordinals hold the sort node's index for now: how many geometries are under it is known after the walk.
				if (!structure.ordered && (node.kind & SceneCapture::kKindOrdered)) {
					structure.ordered = node.key;
					structure.orderedIndex = level->sort;
				}
				if (node.kind & SceneCapture::kKindFadeNode)
					structure.fadeNodes.emplace_back(node.key, level->sort);
				own(node);
				if (!multiBound && node.rtti == a_multiBound)
					multiBound = node.key;
				if (same && node.userData == record.userData)
					top = node.key;
				else
					same = false;
			}
			if (!record.userData) {
				geometry.listedRoot = multiBound;
				geometry.listedAbove = !multiBound;
			} else if (!record.IsActorCharacter()) {
				geometry.listedRoot = top;
				geometry.listedAbove = same;
			}
		}
		while (!levels.empty())
			leave();
		// The engine counts the geometries under a sort node by ascending slot. This walk goes by descending slot at every node, and a geometry
		// has no children, so a geometry's ordinal is the number of those after it under the same node.
		for (std::uint32_t i = 0; i < out.geometries.size(); ++i) {
			auto& structure = out.geometries[i].structure;
			if (structure.ordered)
				structure.orderedIndex = out.sortNodes[structure.orderedIndex].last - 1 - i;
			for (auto& [node, index] : structure.fadeNodes)
				index = out.sortNodes[index].last - 1 - i;
		}
		return out;
	}

	/**
	* @brief The install of the attach numbered a_ticket, in its hook: the records, the watched nodes and the structures of its geometries,
	* as the world's. Returns its geometries: their placements are the caller's, after it, and then NoteBack with a_attach's objects.
	* a_engine reads the engine, on this thread:
	* - Order(): the number of a read or write, as SceneIndex's constructor takes them.
	* - Pointers(geometry): its GeometryValues.
	* - ReadProperty(property, values), ReadAlpha(alpha, values): the values into a record's. False when they are the same.
	* - Watch(node): the node's record and binding, for this attach.
	* - SharedFadeNode(node): whether it is a fade node that outlives every scene graph, so it may be read off a geometry's chain.
	* - Gate(node): its GateAt.
	* - Above(root, visit): visit(AboveNode) for each parent of root, nearest first.
	* - Reference(geometry): the index's reference on it.
	* - Ordinals(node, out): the geometries' ordinals under a sort node.
	*/
	template <class Types, class EngineReads>
	std::vector<const void*> InstallAttach(SceneIndex<Types>& a_index, PreparedAttach<Types>& a_attach, std::uint64_t a_ticket, EngineReads&& a_engine)
	{
		using Index = SceneIndex<Types>;
		using Seeded = Records<GeometryValues>::Seeded;
		a_index.NoteReturning(a_attach.objects, a_ticket);
		for (const void* node : a_index.BoundInWorld(a_attach.objects))
			a_engine.Watch(node);
		if (a_attach.geometries.empty())
			return {};

		std::vector<AboveNode<Types>> above;
		a_engine.Above(a_attach.root, [&](const AboveNode<Types>& a_node) { above.push_back(a_node); });
		const void *multiBoundAbove = nullptr, *referenceAbove = nullptr;  // ListedRootOf's, as far as the nodes above decide it
		for (const auto& node : above)
			if (node.multiBound) {
				multiBoundAbove = node.node;
				break;
			}
		for (const auto& node : above) {
			if (node.reference != a_attach.rootReference)
				break;
			referenceAbove = node.node;
		}
		ankerl::unordered_dense::map<const void*, typename Index::GateAt> gates;
		for (const void* node : a_attach.gates)
			gates.emplace(node, a_engine.Gate(node));

		// Copies of a model share their properties: each is read once, and its other users only counted.
		ankerl::unordered_dense::map<const void*, const void*> properties;  // property -> its fade node
		KeySet alphas, watched;
		const auto useProperty = [&](const void* a_property) -> const void* {
			if (!a_property)
				return nullptr;
			auto [it, first] = properties.try_emplace(a_property, nullptr);
			if (first || !a_index.properties.AddUser(a_property))
				a_index.properties.Use(a_property, [&](auto& a_values) {
					const bool changed = a_engine.ReadProperty(a_property, a_values);
					it->second = a_values.fadeNode;
					return changed;
				});
			return it->second;
		};
		const auto useAlpha = [&](const void* a_alpha) {
			if (a_alpha && (alphas.insert(a_alpha).second || !a_index.alphas.AddUser(a_alpha)))
				a_index.alphas.Use(a_alpha, [&](auto& a_values) { return a_engine.ReadAlpha(a_alpha, a_values); });
		};
		const auto watch = [&](const void* a_node) {
			if (a_node && watched.insert(a_node).second)
				a_engine.Watch(a_node);
		};

		std::vector<typename Index::Walked> walked;
		walked.reserve(a_attach.geometries.size());
		bool orderedAbove = false;
		for (std::size_t i = 0; i < a_attach.geometries.size(); ++i) {
			const void* const key = a_attach.geometryKeys[i];
			auto& [structure, listedRoot, listedAbove] = a_attach.geometries[i];
			std::array<const void*, 2> fadeNodes{};
			// The properties are used before the record names them, and the ones it named let go after, so a leave at any moment lets go of the
			// ones the record names.
			auto seeded = Seeded::Outdated;
			for (;;) {
				const auto order = a_engine.Order();
				const GeometryValues values = a_engine.Pointers(key);
				fadeNodes = { useProperty(values.property), useProperty(values.layer) };
				useAlpha(values.alpha);
				GeometryValues before;
				seeded = a_index.geometries.Seed(key, a_ticket, order, values, before);
				if (seeded != Seeded::Entered) {
					const auto& gone = seeded == Seeded::Again ? before : values;
					a_index.properties.RemoveUser(gone.property);
					a_index.properties.RemoveUser(gone.layer);
					a_index.alphas.RemoveUser(gone.alpha);
				}
				// A new record: a swap since the read found none to write.
				if (seeded == Seeded::Stale || seeded == Seeded::Again || (seeded == Seeded::Entered && a_engine.Pointers(key) == values))
					break;
			}
			if (seeded == Seeded::Stale)
				continue;

			for (std::size_t up = 0; up < above.size() && structure.chain.size() < a_attach.maxDepth; ++up) {
				const auto& node = above[up];
				structure.chain.push_back(node.node);
				if (node.gate) {
					structure.gates.push_back(*node.gate);
					structure.gates.back().at = static_cast<std::uint16_t>(structure.chain.size() - 1);
				}
				if (!structure.ordered && node.ordered) {
					structure.ordered = node.node;
					orderedAbove = true;
				}
				if (node.fade)
					structure.fadeNodes.emplace_back(node.node, kNotFound);
				if (node.reference && node.owned) {
					if (structure.owners.empty()) {
						structure.ownerType = node.formType;
						structure.ownerID = node.formID;
						structure.mainOwned = node.mainOwned;
					}
					structure.owners.push_back(node.reference);
					structure.ownerForms.push_back({ node.formType, node.formID });
					structure.ownersAt.push_back(static_cast<std::uint16_t>(structure.chain.size()));
				}
			}
			if (!gates.empty())
				for (auto& gate : structure.gates)
					if (const auto it = gates.find(structure.chain[gate.at]); it != gates.end()) {
						const auto at = gate.at;
						gate = it->second;
						gate.at = at;
					}

			// A fade node is read only while it is one of the geometry's parents. Off the chain it is left unwatched: the entry then misses a
			// record, and its row is made at its sample.
			for (const void* node : fadeNodes)
				if (node && (std::ranges::find(structure.chain, node) != structure.chain.end() || a_engine.SharedFadeNode(node)))
					watch(node);
			if (listedAbove)
				if (const void* top = listedRoot ? referenceAbove : multiBoundAbove)
					listedRoot = top;
			watch(listedRoot);
			watch(structure.ordered);
			structure.geometry = a_engine.Reference(key);
			structure.world = true;
			structure.ticket = a_ticket;
			walked.push_back({ key, std::move(structure) });
		}

		// What hangs under a node above the root is not in the capture.
		typename Index::SortNodes ordinals;
		const auto number = [&](const void* a_node) { a_engine.Ordinals(a_node, ordinals.emplace_back(a_node, typename Index::Ordinals{}).second); };
		const void* ordered = nullptr;
		for (const auto& node : above) {
			const bool orders = node.ordered && !ordered && orderedAbove;
			if (orders)
				ordered = node.node;
			if (orders || node.fade)
				number(node.node);
		}
		std::vector<const void*> behind;
		a_index.LinkWalked(walked, ordinals, a_attach.sortNodes, a_ticket, &behind);
		if (!behind.empty()) {
			// A newer attach put geometries under these, so the capture's ordinals are behind.
			ordinals.clear();
			for (const void* node : behind)
				number(node);
			const std::unique_lock lock(a_index.structureLock);
			for (const auto& [node, at] : ordinals)
				a_index.ApplyOrdinals(node, at);
		}
		return std::move(a_attach.geometryKeys);
	}
}
