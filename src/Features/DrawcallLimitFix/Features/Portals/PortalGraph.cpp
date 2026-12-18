// The portal graph's copy (PortalGraph.h). Sizes are the classes' (CommonLibSSE-NG's static_asserts); offsets are PortalShapes.h's.

#include "Features/DrawcallLimitFix/Features/Portals/PortalGraph.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <atomic>
#include <bit>
#include <cstring>

namespace DCLF::Portals
{
	namespace
	{
		using namespace PortalShapes;
		using Ports::Bound;

		constexpr std::size_t kGraphBytes = 0xC8;  // BSPortalGraph
		constexpr std::size_t kRoomBytes = 0x180;  // BSMultiBoundRoom up to its joined list's count (+0x178)
		constexpr std::size_t kMultiBoundBytes = 0x20;
		constexpr std::size_t kPortalBytes = 0x130;
		constexpr std::size_t kPlaneBytes = 0x118;
		constexpr std::size_t kBoxBytes = 0x1E8;
		constexpr std::size_t kRoomMultiBound = 0x128, kRoomJoined = 0x168, kMultiBoundShape = 0x18;

		alignas(16) constexpr std::byte kZeros[0x200]{};
		static_assert(sizeof(kZeros) >= kBoxBytes);

		std::atomic<std::uint64_t> misses{ 0 };

		/** @brief Logs a class the copy does not know, once per vtable. Game thread. */
		void NoteUnknown(const char* a_what, const void* a_object)
		{
			static ankerl::unordered_dense::set<std::uintptr_t> seen;
			const auto vtable = a_object ? *static_cast<const std::uintptr_t*>(a_object) : 0;
			if (seen.insert(vtable).second)
				logger::warn("[DCLF] portal graph copy: {} {} has vtable {:X}, not one the walk's ports know; the copy walks it as {}", a_what, a_object,
					vtable ? vtable - REL::Module::get().base() : 0, std::string_view(a_what) == "room" ? "a BSMultiBoundRoom" : "no shape");
		}
	}

	const GraphCopy::Entry* GraphCopy::Find(const void* a_object) const
	{
		const auto it = objects.find(a_object);
		return it == objects.end() ? nullptr : &it->second;
	}

	const std::byte* GraphCopy::Bytes(const void* a_object) const
	{
		if (const auto* entry = Find(a_object))
			return arena.data() + entry->offset;
		const auto count = misses.fetch_add(1, std::memory_order_relaxed) + 1;
		if (std::has_single_bit(count))
			logger::warn("[DCLF] portal graph copy: object {} read but not copied; it reads as zeros. Occurrences: {}", a_object, count);
		return kZeros;
	}

	std::span<const void* const> GraphCopy::List(const void* a_owner, std::size_t a_head) const
	{
		const auto it = lists.find(reinterpret_cast<std::uintptr_t>(a_owner) + a_head);
		if (it == lists.end())
			return {};
		return { items.data() + it->second.first, it->second.count };
	}

	bool GraphCopy::IsPlane(const void* a_occluder) const
	{
		const auto* entry = Find(a_occluder);
		return entry && (entry->kind == Kind::Plane || entry->kind == Kind::Portal);
	}

	bool GraphCopy::IsPortal(const void* a_plane) const
	{
		const auto* entry = Find(a_plane);
		return entry && entry->kind == Kind::Portal;
	}

	Ports::Bound GraphCopy::BoundOf(const void* a_shape) const
	{
		const auto* entry = Find(a_shape);
		return entry ? entry->bound : Bound::None;
	}

	bool GraphCopy::RoomHolds(const void* a_room, const float a_point[3]) const
	{
		const auto holds = [&](const void* a_multiBound) {
			// BSMultiBound vfunc 0x25 (0x140e085b0): its shape's vfunc 0x2C, false without a shape.
			const void* shape = a_multiBound ? Engine::At<const void*>(Bytes(a_multiBound), kMultiBoundShape) : nullptr;
			return shape && Ports::Contains(BoundOf(shape), Bytes(shape), a_point);
		};
		const auto* room = Bytes(a_room);
		if (holds(Engine::At<const void*>(room, kRoomMultiBound)))
			return true;
		if (ListCount(room, kRoomJoined) == 0)
			return false;
		for (const void* joined : List(a_room, kRoomJoined))
			if (holds(joined))
				return true;
		return false;
	}

	std::uint64_t GraphCopy::Misses()
	{
		return misses.load(std::memory_order_relaxed);
	}

	bool GraphCopy::Add(const void* a_object, std::size_t a_size, Kind a_kind, Bound a_bound)
	{
		if (!a_object || objects.contains(a_object))
			return false;
		const auto offset = static_cast<std::uint32_t>((arena.size() + 15) & ~std::size_t(15));
		arena.resize(offset + a_size);
		std::memcpy(arena.data() + offset, a_object, a_size);
		objects.emplace(a_object, Entry{ offset, static_cast<std::uint32_t>(a_size), a_kind, a_bound });
		return true;
	}

	std::vector<const void*> GraphCopy::AddList(const void* a_owner, std::size_t a_head)
	{
		// A copy of the items for the caller to walk: adding their objects adds lists, which may move items.
		std::vector<const void*> list;
		ForList(a_owner, a_head, [&](const void* a_item) { list.push_back(a_item); });
		lists.insert_or_assign(reinterpret_cast<std::uintptr_t>(a_owner) + a_head, Range{ static_cast<std::uint32_t>(items.size()), static_cast<std::uint32_t>(list.size()) });
		items.insert(items.end(), list.begin(), list.end());
		return list;
	}

	void GraphCopy::AddShape(const void* a_shape)
	{
		static const std::uintptr_t aabb = RE::VTABLE_BSMultiBoundAABB[0].address();
		static const std::uintptr_t obb = RE::VTABLE_BSMultiBoundOBB[0].address();
		static const std::uintptr_t sphere = RE::VTABLE_BSMultiBoundSphere[0].address();
		if (!a_shape || objects.contains(a_shape))
			return;
		if (Engine::VtableIs(a_shape, aabb))
			Add(a_shape, 0x40, Kind::Shape, Bound::AABB);
		else if (Engine::VtableIs(a_shape, obb))
			Add(a_shape, 0x68, Kind::Shape, Bound::OBB);
		else if (Engine::VtableIs(a_shape, sphere))
			Add(a_shape, 0x28, Kind::Shape, Bound::Sphere);
		else {
			NoteUnknown("multibound shape", a_shape);
			Add(a_shape, 0x18, Kind::Shape, Bound::None);
		}
	}

	void GraphCopy::AddMultiBound(const void* a_multiBound)
	{
		if (Add(a_multiBound, kMultiBoundBytes, Kind::MultiBound))
			AddShape(Engine::At<const void*>(a_multiBound, kMultiBoundShape));
	}

	void GraphCopy::AddOccluder(const void* a_occluder)
	{
		if (!a_occluder || objects.contains(a_occluder))
			return;
		if (!PortalShapes::IsPlane(a_occluder)) {
			Add(a_occluder, kBoxBytes, Kind::Box);
			AddShape(Engine::At<const void*>(a_occluder, kBoxBound));
			return;
		}
		if (Engine::RttiIs(a_occluder, "BSPortal")) {
			AddPortal(a_occluder);
			return;
		}
		Add(a_occluder, kPlaneBytes, Kind::Plane);
		for (const auto link : kPlaneLinks)
			AddOccluder(Engine::At<const void*>(a_occluder, link));
	}

	void GraphCopy::AddPortal(const void* a_portal)
	{
		if (!Add(a_portal, kPortalBytes, Kind::Portal))
			return;
		for (const auto link : kPlaneLinks)
			AddOccluder(Engine::At<const void*>(a_portal, link));
		AddRoom(Engine::At<const void*>(a_portal, kPortalRoomA));
		AddRoom(Engine::At<const void*>(a_portal, kPortalRoomB));
	}

	void GraphCopy::AddRoom(const void* a_room)
	{
		static const std::uintptr_t roomClass = RE::VTABLE_BSMultiBoundRoom[0].address();
		if (!a_room || objects.contains(a_room))
			return;
		if (!Engine::VtableIs(a_room, roomClass))
			NoteUnknown("room", a_room);
		Add(a_room, kRoomBytes, Kind::Room);
		AddMultiBound(Engine::At<const void*>(a_room, kRoomMultiBound));
		for (const void* joined : AddList(a_room, kRoomJoined))
			AddMultiBound(joined);
		for (const void* occluder : AddList(a_room, kRoomOccluders))
			AddOccluder(occluder);
		for (const void* portal : AddList(a_room, kRoomPortals))
			AddPortal(portal);
	}

	std::shared_ptr<const GraphCopy> GraphCopy::Take(const void* a_graph, std::uint64_t a_graphVersion, std::span<const void* const> a_rooms,
		std::span<const Shared> a_shared, const ankerl::unordered_dense::map<const void*, std::array<std::uint8_t, 4>>& a_edgeFlags)
	{
		auto copy = std::make_shared<GraphCopy>();
		copy->graph = a_graph;
		copy->graphVersion = a_graphVersion;
		copy->rooms.assign(a_rooms.begin(), a_rooms.end());
		copy->shared.assign(a_shared.begin(), a_shared.end());
		copy->edgeFlags = a_edgeFlags;
		if (!a_graph)
			return copy;
		copy->Add(a_graph, kGraphBytes, Kind::Graph);
		if (const auto* rooms = Engine::At<const void* const*>(a_graph, kGraphRooms)) {
			const std::uint32_t count = Engine::At<std::uint32_t>(a_graph, kGraphRoomCount);
			copy->Add(rooms, std::max<std::size_t>(count, 1) * sizeof(void*), Kind::Array);
			for (std::uint32_t i = 0; i < count; ++i)
				copy->AddRoom(rooms[i]);
		}
		for (const void* occluder : copy->AddList(a_graph, kGraphOccluders))
			copy->AddOccluder(occluder);
		for (const void* portal : copy->AddList(a_graph, kGraphPortals))
			copy->AddPortal(portal);
		return copy;
	}
}
