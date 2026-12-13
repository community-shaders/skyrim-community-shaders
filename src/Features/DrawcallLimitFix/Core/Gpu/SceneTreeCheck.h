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
	* @brief The scene index against a version of the tree that has the same edits: what each geometry's structure and sort node says, and which
	* geometries answer to a reference. a_index's leaves are done and nothing edits it. a_maxDepth is the most
	* parents a structure keeps. a_first is the number of the world root's own capture: what only it brought came before a_index's first edit.
	*/
	template <class Types, class Version>
	void CompareTree(SceneIndex<Types>& a_index, const Version& a_tree, std::size_t a_maxDepth, std::uint64_t a_first, IndexReport& a_report)
	{
		using Entry = std::remove_cvref_t<decltype(a_tree.entries[0])>;
		const std::shared_lock structures(a_index.structureLock);
		const auto both = [](std::size_t a_one, std::size_t a_two) { return std::to_string(a_one) + " against " + std::to_string(a_two); };

		std::vector<const void*> chain, owners, fades;
		ankerl::unordered_dense::map<const void*, std::uint32_t> members;  // by reference, the geometries in the world
		for (const auto& [geometry, structure] : a_index.structures) {
			++a_report.checked;
			const auto* entry = a_tree.Find(geometry);
			chain.clear(), owners.clear(), fades.clear();
			const void* ordered = nullptr;
			const auto own = [&](const Entry& a_object) {
				if (a_object.reference)
					owners.push_back(a_object.reference);
			};
			if (entry)
				own(*entry);
			if (!entry || !a_tree.Above(*entry, a_maxDepth, [&](const Entry& a_node) {
					chain.push_back(a_node.key);
					own(a_node);
					if (!ordered && (a_node.kind & SceneCapture::kKindOrdered))
						ordered = a_node.key;
					if (a_node.kind & SceneCapture::kKindFadeNode)
						fades.push_back(a_node.key);
				})) {
				a_report.Add("tree: not in the world", geometry, entry ? "known" : "unknown");
				continue;
			}
			if (chain != structure.chain)
				a_report.Add("tree: chain", geometry, both(chain.size(), structure.chain.size()));
			if (ordered != structure.ordered)
				a_report.Add("tree: ordered node", geometry);
			if (!std::ranges::equal(fades, structure.fadeNodes, {}, {}, [](const auto& a_node) { return a_node.first; }))
				a_report.Add("tree: fade nodes", geometry);
			std::ranges::sort(owners);
			owners.erase(std::ranges::unique(owners).begin(), owners.end());
			for (const void* owner : owners)
				++members[owner];
		}
		for (std::uint32_t at = 0; at < a_tree.entries.Size(); ++at) {
			const auto& entry = a_tree.entries[at];
			if (!entry.key || !entry.Geometry() || a_index.structures.contains(entry.key) || !a_tree.InWorld(entry))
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
				found += a_index.structures.contains(a_tree.entries[row->members[n]].key);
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
				if (const auto it = a_index.structures.find(geometry); it != a_index.structures.end()) {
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
	}
}
