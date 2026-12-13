#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndex.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneTree.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace DCLF::ScenePublish
{
	/**
	* @brief The scene index against a version of the tree that has the same edits: what each in-world geometry's structure, watched node and
	* sort node says, and which geometries answer to a reference. a_index's leaves are done and nothing edits it. a_maxDepth is the most
	* parents a structure keeps. a_first is the number of the world root's own capture: what only it brought came before a_index's first edit.
	* a_placeless is a watched node that hangs nowhere, the engine's shared fade node, or null.
	*/
	template <class Types, class Version>
	void CompareTree(SceneIndex<Types>& a_index, const Version& a_tree, std::size_t a_maxDepth, std::uint64_t a_first, const void* a_placeless, IndexReport& a_report)
	{
		using Entry = std::remove_cvref_t<decltype(a_tree.entries[0])>;
		using Index = SceneIndex<Types>;
		const std::shared_lock structures(a_index.structureLock);
		const auto inWorld = [&](const void* a_geometry) {
			const auto it = a_index.structures.find(a_geometry);
			return it != a_index.structures.end() && it->second.world;
		};
		const auto both = [](std::size_t a_one, std::size_t a_two) { return std::to_string(a_one) + " against " + std::to_string(a_two); };

		std::vector<const void*> chain, owners;
		std::vector<typename Index::GateAt> gates;
		std::vector<const Entry*> above;  // the owners' objects, nearest first
		// What hangs above a_entry, its own reference included. The index names a parentless root's reference for a watched node and for the
		// keys of its writers, but not in a structure (a_loose false).
		const auto walk = [&](const Entry& a_entry, bool a_loose) {
			chain.clear(), owners.clear(), gates.clear(), above.clear();
			const auto own = [&](const Entry& a_object) {
				if (a_object.reference && (a_loose || !a_object.loose))
					owners.push_back(a_object.reference), above.push_back(&a_object);
			};
			own(a_entry);
			return a_tree.Above(a_entry, a_maxDepth, [&](const Entry& a_node) {
				chain.push_back(a_node.key);
				if (a_node.gate)
					gates.push_back({ static_cast<std::uint16_t>(chain.size() - 1), static_cast<typename Types::GateKind>(a_node.gate - 1), a_node.cullingMode, a_node.shape });
				own(a_node);
			});
		};

		ankerl::unordered_dense::map<const void*, std::uint32_t> members;  // by reference, the geometries in the world
		for (const auto& [geometry, structure] : a_index.structures) {
			if (!structure.world)
				continue;
			++a_report.checked;
			const auto* entry = a_tree.Find(geometry);
			if (!entry || !walk(*entry, false)) {
				a_report.Add("tree: not in the world", geometry, entry ? "known" : "unknown");
				continue;
			}
			if (chain != structure.chain)
				a_report.Add("tree: chain", geometry, both(chain.size(), structure.chain.size()));
			if (gates != structure.gates)
				a_report.Add("tree: gates", geometry, both(gates.size(), structure.gates.size()));
			if (owners != structure.owners)
				a_report.Add("tree: references", geometry, both(owners.size(), structure.owners.size()));
			else
				for (std::size_t n = 0; n < owners.size(); ++n)
					if (static_cast<typename Types::FormType>(above[n]->formType) != structure.ownerForms[n].first ||
						static_cast<typename Types::FormID>(above[n]->formID) != structure.ownerForms[n].second)
						a_report.Add("tree: a reference's form", geometry);
			if ((!above.empty() && above.front()->mainOwned) != structure.mainOwned)
				a_report.Add("tree: the main thread's", geometry);
			const void* ordered = nullptr;
			std::vector<const void*> fades;
			(void)a_tree.Above(*entry, a_maxDepth, [&](const Entry& a_node) {
				if (!ordered && (a_node.kind & SceneCapture::kKindOrdered))
					ordered = a_node.key;
				if (a_node.kind & SceneCapture::kKindFadeNode)
					fades.push_back(a_node.key);
			});
			if (ordered != structure.ordered)
				a_report.Add("tree: ordered node", geometry);
			if (!std::ranges::equal(fades, structure.fadeNodes, {}, {}, [](const auto& a_node) { return a_node.first; }))
				a_report.Add("tree: fade nodes", geometry);
			(void)walk(*entry, true);
			std::ranges::sort(owners);
			owners.erase(std::ranges::unique(owners).begin(), owners.end());
			for (const void* owner : owners)
				++members[owner];
		}
		for (std::uint32_t at = 0; at < a_tree.entries.Size(); ++at) {
			const auto& entry = a_tree.entries[at];
			if (!entry.key || !entry.Geometry() || inWorld(entry.key) || !a_tree.InWorld(entry))
				continue;
			if (entry.link == a_first)
				++a_report.early;
			else
				a_report.Add("tree: only there in the world", entry.key);
		}

		// A reference's list, which its writers' publishes follow.
		for (const auto& [reference, count] : members) {
			const auto* row = a_tree.MembersOf(reference);
			std::uint32_t found = 0;
			for (std::uint32_t n = 0; row && n < row->count; ++n)
				found += inWorld(a_tree.entries[row->members[n]].key);
			if (found != count)
				a_report.Add("tree: a reference's geometries", reference, both(found, count));
		}

		// The order of the geometries that sort by a node. One with a nearer ordered node has an ordinal under that one alone.
		std::vector<std::pair<std::uint32_t, const void*>> ordinals;
		std::vector<const void*> order;
		ankerl::unordered_dense::set<const void*> sorting;
		for (const auto& [node, listed] : a_index.sorted) {
			ordinals.clear();
			for (const void* geometry : listed)
				if (const auto it = a_index.structures.find(geometry); it != a_index.structures.end() && it->second.world) {
					if (it->second.ordered == node)
						ordinals.emplace_back(it->second.orderedIndex, geometry);
					else if (const auto fade = std::ranges::find(it->second.fadeNodes, node, [](const auto& a_node) { return a_node.first; }); fade != it->second.fadeNodes.end())
						ordinals.emplace_back(fade->second, geometry);
				}
			if (ordinals.empty())
				continue;
			std::ranges::sort(ordinals);
			order.clear();
			sorting.clear();
			for (const auto& [at, geometry] : ordinals)
				sorting.insert(geometry);
			if (const auto* entry = a_tree.Find(node))
				a_tree.Under(*entry, [&](const Entry& a_object) {
					if (sorting.contains(a_object.key))
						order.push_back(a_object.key);
				});
			if (!std::ranges::equal(order, ordinals, {}, {}, [](const auto& a_at) { return a_at.second; }))
				a_report.Add("tree: order under a sort node", node, both(order.size(), ordinals.size()));
		}

		const std::shared_lock bounds(a_index.boundLock);
		for (const auto& [node, bound] : a_index.boundNodes) {
			if (!bound.world || node == a_placeless)
				continue;
			++a_report.checked;
			const auto* entry = a_tree.Find(node);
			if (!entry || !walk(*entry, true)) {
				a_report.Add("tree: watched node not in the world", node, entry ? "known" : "unknown");
				continue;
			}
			if (chain != bound.chain)
				a_report.Add("tree: watched node's chain", node, both(chain.size(), bound.chain.size()));
			if ((owners.empty() ? nullptr : owners.front()) != bound.owner)
				a_report.Add("tree: watched node's reference", node);
		}
	}
}
