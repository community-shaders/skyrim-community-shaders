#pragma once

// An immutable copy of the portal graph the main walk reads, so a walk can run on any thread with any camera (PortalViews::WalkCopy).
// The game thread takes it in Build, before its walk, and the main context carries it to the render side.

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
	 * @brief The bytes of every graph object the main walk reads: the graph, its room array, rooms, multibounds and their shapes, portals,
	 * occlusion planes and boxes, with each list's items. Pointers inside the copies keep the engine's values. They serve as identities
	 * and as keys into this copy; nothing follows them into engine memory. Read-only once built, so any thread.
	 */
	class GraphCopy
	{
	public:
		/** @brief What an object is, decided on the game thread when it was copied. */
		enum class Kind : std::uint8_t
		{
			Graph,
			Array,
			Room,
			MultiBound,
			Shape,  // a multibound's shape; its Bound says which
			Portal,
			Plane,
			Box,
		};

		const void* graph = nullptr;
		std::uint64_t graphVersion = 0;
		// The graph's rooms and portal shared nodes in the walk's numbering (PortalViews' roomList and sharedNodes).
		std::vector<const void*> rooms;
		struct Shared
		{
			const void* node = nullptr;
			std::array<const void*, 2> rooms{};
		};
		std::vector<Shared> shared;
		// The shapes' edge flags as the engine walk found them: they persist across walks, and the walk reads and writes them.
		ankerl::unordered_dense::map<const void*, std::array<std::uint8_t, 4>> edgeFlags;

		/** @brief The copy of a_object's bytes. An object the copy lacks reads as zeros, and counts in Misses. */
		const std::byte* Bytes(const void* a_object) const;
		/** @brief The items of the list whose head is a_owner + a_head, in the engine's order. */
		std::span<const void* const> List(const void* a_owner, std::size_t a_head) const;
		/** @brief An occluder's class: true for a plane or a portal (BSOcclusionShape vfunc 0x25), false for a box. */
		bool IsPlane(const void* a_occluder) const;
		/** @brief Whether a plane is a BSPortal. */
		bool IsPortal(const void* a_plane) const;
		/** @brief A multibound shape's class. */
		PortalShapes::Ports::Bound BoundOf(const void* a_shape) const;
		/** @brief BSMultiBoundRoom::QPointWithin (0x140e08ce0): the room's multibound, or one joined to it, holds the point. */
		bool RoomHolds(const void* a_room, const float a_point[3]) const;

		std::size_t Objects() const { return objects.size(); }
		std::size_t Size() const { return arena.size(); }
		/** @brief Reads of objects the copy lacks, over the process. */
		static std::uint64_t Misses();

		/** @brief Copies the graph the game thread walks. Game thread, Build, after the room and shared node indexes. */
		static std::shared_ptr<const GraphCopy> Take(const void* a_graph, std::uint64_t a_graphVersion, std::span<const void* const> a_rooms,
			std::span<const Shared> a_shared, const ankerl::unordered_dense::map<const void*, std::array<std::uint8_t, 4>>& a_edgeFlags);

	private:
		struct Entry
		{
			std::uint32_t offset = 0;
			std::uint32_t size = 0;
			Kind kind = Kind::Graph;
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
