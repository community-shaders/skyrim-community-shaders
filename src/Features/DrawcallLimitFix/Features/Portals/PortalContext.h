#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <ankerl/unordered_dense.h>

namespace DCLF::Portals
{
	class GraphCopy;

	/** @brief Node to index. Replaced whole when the graph changes, never edited. */
	using RoomIndex = ankerl::unordered_dense::map<const void*, std::uint32_t>;

	/** @brief a_node's index, or -1 when a_index is null or lacks it. */
	inline std::int32_t GraphIndexOf(const RoomIndex* a_index, const void* a_node)
	{
		if (a_index)
			if (const auto it = a_index->find(a_node); it != a_index->end())
				return static_cast<std::int32_t>(it->second);
		return -1;
	}

	/** @brief One walk's results, immutable once published. Its identity travels with room membership, queries and verdicts. */
	struct Context
	{
		std::uint64_t generation = 0, roomsGeneration = 0;
		// A light's. The main walk's come from the render side's own walk (DrawnPrograms).
		std::vector<std::uint32_t> programs;
		// Room to graph room index, null without a graph.
		std::shared_ptr<const RoomIndex> rooms;
		// Each portal shared node to its program, after the rooms' programs. Null in a light's context, as alwaysRender and graph are.
		std::shared_ptr<const RoomIndex> sharedPrograms;
		// The graph's always-render children (BSPortalGraph +0x58), parentless roots ShadowSceneNode::OnVisible culls after the rooms, and
		// their program, the last.
		std::shared_ptr<const ankerl::unordered_dense::set<const void*>> alwaysRender;
		std::uint32_t alwaysRenderProgram = UINT32_MAX;
		// For the render side's walk at the drawn camera (DrawnPrograms). Null without a graph.
		std::shared_ptr<const GraphCopy> graph;
		// The camera's room in the game half's walk, where the walk at the drawn camera starts too while the room holds it. Identity only.
		const void* cameraRoom = nullptr;
		// By room index and by shared node, whether the engine's visibility map holds it (PortalViews::RoomVisible). Empty without a graph.
		std::vector<std::uint8_t> roomReached, sharedVisible;
		// The crossed portals' shared nodes, which the visibility map holds with an empty frustum (Traverse, AE 106378+0x624).
		// Identities only, never dereferenced.
		std::vector<const void*> sharedNodes;
	};
	using ContextHold = std::shared_ptr<const Context>;

	/** @brief As the shaders read it. The destination does not depend on the query's place in a program bucket. */
	struct Query
	{
		std::array<float, 4> bound{};
		std::uint32_t program = UINT32_MAX, flags = 0, destination = 0, generation = 0;
	};
	static_assert(sizeof(Query) == 32);

	/** @brief As the shaders write it. A verdict counts only when its generation matches. */
	struct Result
	{
		std::uint32_t generation = 0;
		std::int32_t visible = -1;
	};
	static_assert(sizeof(Result) == 8);
}
