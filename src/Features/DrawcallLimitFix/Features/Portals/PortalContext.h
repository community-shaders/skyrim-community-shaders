#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include <ankerl/unordered_dense.h>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Portals
{
	class GraphCopy;

	/** @brief A portal graph's rooms: room -> graph room index. Replaced whole when the graph changes, never edited. */
	using RoomIndex = ankerl::unordered_dense::map<const void*, std::uint32_t>;

	/** @brief CPU-owned immutable context. Its identity travels with room membership, queries and verdicts. */
	struct Context
	{
		enum class Kind : std::uint32_t
		{
			Camera,
			PointLight
		};
		Kind kind = Kind::Camera;
		std::uint32_t frame = 0;
		std::uint64_t generation = 0, roomsGeneration = 0;
		// Not the accumulation process's sphere and plane. FUN_141519d20 sets those per shadow-map descriptor, so an accumulation consumer supplies its own.
		std::array<float, 4> walkSphere{}, walkPlane{};
		bool strict = false, bothSides = true;
		std::vector<std::uint32_t> programs;
		// The walk's graph rooms (PortalViews::ProgramOf), null without a graph.
		std::shared_ptr<const RoomIndex> rooms;
		// The main walk's portal shared nodes, each to its program (after the rooms' programs). Null in a light's context.
		std::shared_ptr<const RoomIndex> sharedPrograms;
		// The main walk's graph's always-render children (BSPortalGraph +0x58), parentless roots ShadowSceneNode::OnVisible culls after
		// the rooms, and their program (the last). Null in a light's context.
		std::shared_ptr<const ankerl::unordered_dense::set<const void*>> alwaysRender;
		std::uint32_t alwaysRenderProgram = UINT32_MAX;
		// The main walk's graph copy, for the render side's walk at the drawn camera (PortalViews::WalkCopy). Null in a light's context
		// and without a graph.
		std::shared_ptr<const GraphCopy> graph;
		// The crossed portals' shared nodes, which its visibility map holds with an empty frustum (Traverse, 0x1414a4804). Identities only, never dereferenced.
		std::vector<const void*> sharedNodes;
	};
	using ContextHold = std::shared_ptr<const Context>;

	/** @brief Independent room identity; a graph replacement invalidates it even if its numeric room index is reused. */
	struct Room
	{
		std::uint64_t generation = 0;
		std::uint32_t index = 0;  // 0: unbound, otherwise graph room index + 1
	};

	/** @brief GPU query ABI: one stable destination, independent of its temporary position in a program bucket. */
	struct Query
	{
		std::array<float, 4> bound{};
		std::uint32_t program = UINT32_MAX, flags = 0, destination = 0, generation = 0;
	};
	static_assert(sizeof(Query) == 32);

	/** @brief GPU result ABI. Consumers must match its generation before using the verdict. */
	struct Result
	{
		std::uint32_t generation = 0;
		std::int32_t visible = -1;
	};
	static_assert(sizeof(Result) == 8);
}
