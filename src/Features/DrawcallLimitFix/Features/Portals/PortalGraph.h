#pragma once

// A copy of the portal graph, which every walk reads (PortalWalk), so a walk can run on any thread with any camera. PortalViews::Build
// takes it on the game thread before its walk, and the main context carries it to the render side.

#include "Features/DrawcallLimitFix/Features/Portals/PortalShapePorts.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <ankerl/unordered_dense.h>

namespace DCLF::Portals
{
	/**
	 * @brief The bytes of every graph object the walk reads, with each list's items. Pointers inside the copies keep the engine's values,
	 * as identities and keys into this copy; nothing follows them into engine memory. Read-only once built, so any thread.
	 */
	class GraphCopy
	{
	public:
		enum class Kind : std::uint8_t
		{
			Room,
			MultiBound,
			Shape,  // a multibound's shape; its Bound says which
			Portal,
			Plane,
			Box,
		};

		using EdgeFlags = ankerl::unordered_dense::map<const void*, std::array<std::uint8_t, 4>>;

		const void* graph = nullptr;     // the engine's, a key
		std::vector<const void*> rooms;  // the graph's list. Program 1 + i is room i's
		/** @brief A portal shared node, with the rooms of the first portal found with it (null: unbound space). */
		struct Shared
		{
			const void* node = nullptr;
			std::array<const void*, 2> rooms{};
			bool operator==(const Shared&) const = default;
		};
		std::vector<Shared> shared;             // once each: the graph's portals', then each room's
		std::vector<const void*> alwaysRender;  // the graph's list: placed references that touch two or more portals
		// The shapes' edge flags as the engine walk found them: they persist across walks, and the walk reads and writes them.
		EdgeFlags edgeFlags;

		/** @brief An object the copy lacks reads as zeros. */
		const std::byte* Bytes(const void* a_object) const;
		/** @brief The items of the list whose head is a_owner + a_head, in the engine's order. */
		std::span<const void* const> List(const void* a_owner, std::size_t a_head) const;
		/** @brief True for a plane or a portal, false for a box (BSOcclusionShape vfunc 0x25). */
		bool IsPlane(const void* a_occluder) const;
		bool IsPortal(const void* a_plane) const;
		PortalShapes::Ports::Bound BoundOf(const void* a_shape) const;
		/** @brief BSMultiBoundRoom::QPointWithin (AE 75890): the room's multibound, or one joined to it, holds the point. */
		bool RoomHolds(const void* a_room, const float a_point[3]) const;

		/** @brief Copies the engine's graph. Game thread. */
		static std::shared_ptr<const GraphCopy> Take(const void* a_graph, EdgeFlags a_edgeFlags);

	private:
		struct Entry
		{
			std::uint32_t offset = 0;
			Kind kind = Kind::Room;
			PortalShapes::Ports::Bound bound = PortalShapes::Ports::Bound::None;
		};
		struct Range
		{
			std::uint32_t first = 0, count = 0;
		};
		const Entry* Find(const void* a_object) const;
		bool Add(const void* a_object, std::size_t a_size, Kind a_kind, PortalShapes::Ports::Bound a_bound = PortalShapes::Ports::Bound::None);
		std::vector<const void*> AddList(const void* a_owner, std::size_t a_head);
		void AddRoom(const void* a_room);
		void AddMultiBound(const void* a_multiBound);
		void AddShape(const void* a_shape);
		void AddOccluder(const void* a_occluder);
		void AddPortal(const void* a_portal);

		std::vector<std::byte> arena;
		ankerl::unordered_dense::map<const void*, Entry> objects;
		ankerl::unordered_dense::map<std::uintptr_t, Range> lists;  // by owner + head
		std::vector<const void*> items;
	};
}
