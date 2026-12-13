#pragma once

#include "Features/DrawcallLimitFix/Core/Engine/Capture/NodeKinds.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndex.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <optional>
#include <vector>

/**
* An in-world attach's structures for the scene index, from the attach's capture. PrepareAttach makes what the capture alone decides and reads
* no engine memory. InstallAttach does the rest in the attach hook: it reads what is above the attached root through its caller and puts both
* in the index. Who hangs under whom, and what follows from it, changes only by a child edit. Each edit has a number, and the index keeps the
* newest, so the capture may be older than its install.
*/
namespace DCLF::ScenePublish
{
	/** @brief What an attach's capture says about the geometries under its root, with the part of each chain above the root still missing. */
	template <class Types>
	struct PreparedAttach
	{
		using Index = SceneIndex<Types>;
		const void* root = nullptr;
		std::size_t maxDepth = 0;                          // the most parents a chain keeps
		std::vector<const void*> objects;                  // the whole subtree
		std::vector<typename Index::Walked> geometries;    // their structures up to the root, the root included
		std::vector<typename Index::SortRange> sortNodes;  // the ordered and fade nodes in the subtree
	};

	/** @brief What an install reads of one node above the attached root. */
	struct AboveNode
	{
		const void* node = nullptr;
		bool ordered = false, fade = false;
	};

	/**
	* @brief a_nodes is a capture's node list: the root first, then its subtree depth first, with a node's children in descending slot order
	* (Engine::ForEachLive). None when the list is not such a walk or is too deep: the caller then walks the live graph.
	*/
	template <class Types, class Nodes>
	std::optional<PreparedAttach<Types>> PrepareAttach(const Nodes& a_nodes, std::size_t a_maxDepth)
	{
		if (std::empty(a_nodes))
			return std::nullopt;
		constexpr std::uint32_t kNone = ~std::uint32_t{ 0 };
		struct Level
		{
			const typename Nodes::value_type* record;
			std::uint32_t sort;  // its index in sortNodes
		};
		PreparedAttach<Types> out;
		out.root = a_nodes.front().key;
		out.maxDepth = a_maxDepth;
		out.objects.reserve(a_nodes.size());
		out.geometries.reserve(static_cast<std::size_t>(std::ranges::count_if(a_nodes, [](const auto& a_record) { return (a_record.kind & SceneCapture::kKindGeometry) != 0; })));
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
				continue;
			}
			auto& [geometry, structure] = out.geometries.emplace_back();
			geometry = record.key;
			constexpr std::size_t kAbove = 8;  // a root's usual depth in the world
			structure.chain.reserve(levels.size() + kAbove);
			for (auto level = levels.rbegin(); level != levels.rend(); ++level) {
				const auto& node = *level->record;
				structure.chain.push_back(node.key);
				// The ordinals hold the sort node's index for now: how many geometries are under it is known after the walk.
				if (!structure.ordered && (node.kind & SceneCapture::kKindOrdered)) {
					structure.ordered = node.key;
					structure.orderedIndex = level->sort;
				}
				if (node.kind & SceneCapture::kKindFadeNode)
					structure.fadeNodes.emplace_back(node.key, level->sort);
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
	* @brief The install of the attach numbered a_ticket, in its hook: the structures of its geometries.
	* a_engine reads the engine, on this thread:
	* - Above(root, visit): visit(AboveNode) for each parent of root, nearest first.
	* - Reference(geometry): the index's reference on it.
	* - Ordinals(node, out): the geometries' ordinals under a sort node.
	*/
	template <class Types, class EngineReads>
	void InstallAttach(SceneIndex<Types>& a_index, PreparedAttach<Types>& a_attach, std::uint64_t a_ticket, EngineReads&& a_engine)
	{
		using Index = SceneIndex<Types>;
		a_index.NoteReturning(a_attach.objects, a_ticket);
		if (a_attach.geometries.empty())
			return;
		std::vector<AboveNode> above;
		a_engine.Above(a_attach.root, [&](const AboveNode& a_node) { above.push_back(a_node); });
		bool orderedAbove = false;
		for (auto& [geometry, structure] : a_attach.geometries) {
			for (std::size_t up = 0; up < above.size() && structure.chain.size() < a_attach.maxDepth; ++up) {
				const auto& node = above[up];
				structure.chain.push_back(node.node);
				if (!structure.ordered && node.ordered) {
					structure.ordered = node.node;
					orderedAbove = true;
				}
				if (node.fade)
					structure.fadeNodes.emplace_back(node.node, kNotFound);
			}
			structure.geometry = a_engine.Reference(geometry);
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
		a_index.LinkWalked(a_attach.geometries, ordinals, a_ticket, a_attach.sortNodes, &behind);
		if (behind.empty())
			return;
		// A newer attach put geometries under these, so the capture's ordinals are behind.
		ordinals.clear();
		for (const void* node : behind)
			number(node);
		a_index.Order(ordinals);
	}
}
