// The portal history's walk side: the walk's row, the graph's description and the graph timeline (PortalHistory.h). The walk's
// thread, in Build: the graph's lists and shapes are read where the walk reads them.

#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace DCLF
{
	namespace
	{
		using namespace PortalShapes;

		// BSMultiBoundRoom's joined multibounds (a list) and its lights (a BSTArray of BSLight*); BSPortalGraph's cell.
		constexpr std::size_t kRoomJoined = 0x168, kRoomLights = 0x180, kGraphCell = 0xC0;
		// BSMultiBoundShape's centre and size (BSMultiBoundAABB's and BSMultiBoundOBB's).
		constexpr std::size_t kShapeBoundCentre = 0x1C, kShapeBoundSize = 0x2C;

		const char* NameOf(const void* a_object)
		{
			const char* name = a_object ? static_cast<const RE::NiAVObject*>(a_object)->name.c_str() : nullptr;  // lifetime-ok: a graph's node, read in the walk
			return name ? name : "";
		}

		const char* ClassOf(const void* a_object)
		{
			const auto* rtti = a_object ? static_cast<const RE::NiObject*>(a_object)->GetRTTI() : nullptr;
			return rtti && rtti->GetName() ? rtti->GetName() : "?";
		}

		std::array<float, 4> BoundOf(const void* a_node)
		{
			const auto& b = static_cast<const RE::NiAVObject*>(a_node)->worldBound;  // lifetime-ok: a graph's node, read in the walk
			return { b.center.x, b.center.y, b.center.z, b.radius };
		}

		const void* SceneGraph()
		{
			const auto* sceneNode = Engine::Global<const std::byte*>(Engine::Address::kShadowSceneNode);
			return sceneNode ? At<const void*>(sceneNode, kSceneNodeGraph) : nullptr;
		}

		// BSMultiBoundRoom::QPointWithin, vfunc 0x3F.
		using QPointWithinFn = bool (*)(const void*, const RE::NiPoint3*);

		std::int32_t IndexIn(const void* a_graph, const void* a_room)
		{
			const auto* rooms = a_graph ? At<const void* const*>(a_graph, kGraphRooms) : nullptr;
			const std::uint32_t count = rooms ? At<std::uint32_t>(a_graph, kGraphRoomCount) : 0;
			for (std::uint32_t i = 0; i < count; ++i)
				if (rooms[i] == a_room)
					return static_cast<std::int32_t>(i);
			return -1;
		}
	}

	namespace Features::Portals::History
	{
		std::vector<std::int32_t> EngineRooms(const void* a_light)
		{
			const void* graph = SceneGraph();
			std::vector<std::int32_t> out;
			for (const auto* room : static_cast<const RE::BSLight*>(a_light)->rooms)  // lifetime-ok: the caller's light, in the selection
				out.push_back(IndexIn(graph, room));
			return out;
		}

		std::vector<std::int32_t> HoldingRooms(const RE::NiPoint3& a_point)
		{
			const void* graph = SceneGraph();
			const auto* rooms = graph ? At<const void* const*>(graph, kGraphRooms) : nullptr;
			const std::uint32_t count = rooms ? At<std::uint32_t>(graph, kGraphRoomCount) : 0;
			std::vector<std::int32_t> out;
			for (std::uint32_t i = 0; i < count; ++i)
				if (rooms[i] && (*reinterpret_cast<QPointWithinFn const* const*>(rooms[i]))[0x3F](rooms[i], &a_point))
					out.push_back(static_cast<std::int32_t>(i));
			return out;
		}
	}

	void PortalViews::NoteTimeline(const void* a_graph, bool a_newGraph, bool a_roomsChanged)
	{
		auto& h = history;
		const std::uint32_t step = Scene::FrameView::Get().SceneStep();
		if (!a_graph) {
			if (h.timelineGraph) {
				Features::Portals::History::NoteTimeline(step, fmt::format("graph {} gone: the scene node has no portal graph", h.timelineGraph));
				h.timelineGraph = nullptr;
				h.timelineRooms = h.timelinePortals = h.timelineOccluders = 0;
			}
			return;
		}
		const std::uint32_t rooms = At<const void* const*>(a_graph, kGraphRooms) ? At<std::uint32_t>(a_graph, kGraphRoomCount) : 0;
		const std::uint32_t portals = ListCount(a_graph, kGraphPortals), occluders = ListCount(a_graph, kGraphOccluders);
		const bool changedGraph = a_graph != h.timelineGraph;
		if (!changedGraph && !a_roomsChanged && rooms == h.timelineRooms && portals == h.timelinePortals && occluders == h.timelineOccluders)
			return;
		std::string what = changedGraph ? fmt::format("graph {} (cell {:08X}){}", a_graph, At<std::uint32_t>(a_graph, kGraphCell), a_newGraph ? " new" : " now the scene node's") :
		                                  fmt::format("graph {}", a_graph);
		if (a_roomsChanged)
			what += ": room list changed, DCLF's room index rebuilt";
		Features::Portals::History::NoteTimeline(step, fmt::format("{}; rooms {} -> {}, graph portals {} -> {}, graph occluders {} -> {}", what, h.timelineRooms, rooms,
														   h.timelinePortals, portals, h.timelineOccluders, occluders));
		h.timelineGraph = a_graph;
		h.timelineRooms = rooms;
		h.timelinePortals = portals;
		h.timelineOccluders = occluders;
	}

	std::string PortalViews::DescribeGraph(const void* a_graph, std::string_view a_why) const
	{
		const auto* graphRooms = At<const void* const*>(a_graph, kGraphRooms);
		const std::uint32_t roomCount = graphRooms ? At<std::uint32_t>(a_graph, kGraphRoomCount) : 0;
		const auto& alwaysRenderArray = *reinterpret_cast<const RE::BSTArray<RE::NiPointer<RE::NiAVObject>>*>(static_cast<const std::byte*>(a_graph) + kGraphAlwaysRender);
		std::string out = fmt::format("[graph {} of cell {:08X} at scene frame {}: {}]\n", a_graph, At<std::uint32_t>(a_graph, kGraphCell), frame.sceneFrame, a_why);
		out += fmt::format("rooms {}, graph portals {}, graph occluders {}, always-render children {}; DCLF's graph version {}, shared nodes {}, engine walk {}\n", roomCount,
			ListCount(a_graph, kGraphPortals), ListCount(a_graph, kGraphOccluders), alwaysRenderArray.size(), graphVersion, sharedNodes.size(),
			Features::Portals::EngineWalkKept() ? "kept" : "skipped (native: rooms' and multibounds' world bounds are not refreshed by it)");
		// The rooms: bound, multibound, cull mode, lists, lights, and the children the bound leaves out.
		for (std::uint32_t i = 0; i < roomCount; ++i) {
			const void* room = graphRooms[i];
			if (!room) {
				out += fmt::format("room {}: null\n", i);
				continue;
			}
			const auto* node = static_cast<const RE::BSMultiBoundNode*>(room);  // lifetime-ok: a room of the graph's list, in the walk
			const auto bound = BoundOf(room);
			std::string shape = "no multibound";
			if (const auto* multi = node->GetRuntimeData().multiBound.get())
				if (const auto* data = multi->data.get())
					shape = fmt::format("{} centre ({:.0f} {:.0f} {:.0f}) size ({:.0f} {:.0f} {:.0f})", ClassOf(data), At<float>(data, kShapeBoundCentre),
						At<float>(data, kShapeBoundCentre + 4), At<float>(data, kShapeBoundCentre + 8), At<float>(data, kShapeBoundSize),
						At<float>(data, kShapeBoundSize + 4), At<float>(data, kShapeBoundSize + 8));
			const auto& lights = *reinterpret_cast<const RE::BSTArray<RE::BSLight*>*>(static_cast<const std::byte*>(room) + kRoomLights);
			std::string lightNames;
			for (const auto* light : lights)
				if (light)
					lightNames += fmt::format("{}{} '{}'{}", lightNames.empty() ? "" : ", ", fmt::ptr(light), light->light ? NameOf(light->light.get()) : "",
						const_cast<RE::BSLight*>(light)->IsShadowLight() ? " shadow" : "");
			// A child whose world bound pokes out of the room's: the room's bound was not refreshed since it moved or attached.
			std::uint32_t children = 0, outside = 0;
			std::string firstOutside;
			const auto* asNode = static_cast<const RE::NiNode*>(room);
			for (const auto& child : asNode->GetChildren()) {
				if (!child)
					continue;
				++children;
				const auto& c = child->worldBound;
				if (c.radius <= 0.0f)
					continue;
				const float dx = c.center.x - bound[0], dy = c.center.y - bound[1], dz = c.center.z - bound[2];
				const float reach = std::sqrt(dx * dx + dy * dy + dz * dz) + c.radius;
				if (reach > bound[3] * 1.001f + 1.0f) {
					if (!outside++)
						firstOutside = fmt::format(" (first '{}' ({:.0f} {:.0f} {:.0f}) r {:.0f}, {:.0f} past)", NameOf(child.get()), c.center.x, c.center.y, c.center.z,
							c.radius, reach - bound[3]);
				}
			}
			out += fmt::format(
				"room {} {} '{}' cull mode {}: bound ({:.0f} {:.0f} {:.0f}) r {:.0f}; {}; joined multibounds {}; portals {}, occluders {}; children {}, "
				"{} outside the bound{}; lights {}: {}\n",
				i, room, NameOf(room), static_cast<std::uint32_t>(node->GetRuntimeData().cullingMode), bound[0], bound[1], bound[2], bound[3], shape,
				ListCount(room, kRoomJoined), ListCount(room, kRoomPortals), ListCount(room, kRoomOccluders), children, outside, firstOutside, lights.size(),
				lightNames.empty() ? std::string("none") : lightNames);
		}
		// The portals, once each, with the lists holding them, against DCLF's shared node index.
		std::vector<const void*> portals;
		ankerl::unordered_dense::map<const void*, std::string> owners;
		const auto add = [&](const void* a_portal, const std::string& a_owner) {
			if (!a_portal)
				return;
			auto [it, added] = owners.try_emplace(a_portal, a_owner);
			if (added)
				portals.push_back(a_portal);
			else
				it->second += ", " + a_owner;
		};
		ForList(a_graph, kGraphPortals, [&](const void* a_portal) { add(a_portal, "graph"); });
		for (std::uint32_t i = 0; i < roomCount; ++i)
			if (graphRooms[i])
				ForList(graphRooms[i], kRoomPortals, [&](const void* a_portal) { add(a_portal, fmt::format("room {}", i)); });
		std::uint32_t notIndexed = 0;
		ankerl::unordered_dense::set<const void*> portalShared;
		for (const void* portal : portals) {
			const void* a = At<const void*>(portal, kPortalRoomA);
			const void* b = At<const void*>(portal, kPortalRoomB);
			const void* shared = At<const void*>(portal, kPortalShared);
			portalShared.insert(shared);
			const auto k = std::ranges::find(sharedNodes, shared, &SharedNode::node);
			std::string program = k != sharedNodes.end() ? fmt::format("program {}", 1 + roomList.size() + (k - sharedNodes.begin())) : std::string("NOT in DCLF's index");
			if (k == sharedNodes.end() && shared)
				++notIndexed;
			out += fmt::format("portal {} of {}: room {} and room {}, shared node {} '{}' {}; centre ({:.0f} {:.0f} {:.0f}) half {:.0f}x{:.0f}\n", portal, owners[portal],
				IndexIn(a_graph, a), IndexIn(a_graph, b), shared, shared ? NameOf(shared) : "", program, At<float>(portal, kShapeCentre),
				At<float>(portal, kShapeCentre + 4), At<float>(portal, kShapeCentre + 8), At<float>(portal, kShapeHalfX), At<float>(portal, kShapeHalfY));
		}
		std::uint32_t staleShared = 0;
		for (const auto& node : sharedNodes)
			if (!portalShared.contains(node.node))
				++staleShared;
		// The occluders, briefly: portals.txt's dump has their states.
		std::uint32_t planeCount = 0, boxCount = 0;
		const auto count = [&](const void* a_occluder) {
			if (a_occluder)
				++(IsPlane(a_occluder) ? planeCount : boxCount);
		};
		ForList(a_graph, kGraphOccluders, count);
		for (std::uint32_t i = 0; i < roomCount; ++i)
			if (graphRooms[i])
				ForList(graphRooms[i], kRoomOccluders, count);
		std::string always;
		for (const auto& child : alwaysRenderArray)
			if (child)
				always += fmt::format("{}'{}' ({:.0f} {:.0f} {:.0f}) r {:.0f}", always.empty() ? "" : ", ", NameOf(child.get()), child->worldBound.center.x,
					child->worldBound.center.y, child->worldBound.center.z, child->worldBound.radius);
		const bool sameRooms = roomList.size() == roomCount && (roomCount == 0 || std::equal(roomList.begin(), roomList.end(), graphRooms));
		bool sameAlways = alwaysRenderList.size() == alwaysRenderArray.size();
		for (std::size_t i = 0; sameAlways && i < alwaysRenderList.size(); ++i)
			sameAlways = alwaysRenderList[i] == alwaysRenderArray[static_cast<std::uint32_t>(i)].get();
		out += fmt::format("occluders: {} planes, {} boxes (graph and rooms, an occluder in two lists counts twice)\n", planeCount, boxCount);
		out += fmt::format("always-render children: {}\n", always.empty() ? std::string("none") : always);
		out += fmt::format(
			"DCLF's indexes against the graph: rooms {}; shared nodes {} indexed, {} portals' shared nodes not in it{}, {} indexed with no portal now{}; "
			"always-render list {}\n",
			sameRooms ? "same" : "DIFFER", sharedNodes.size(), notIndexed, notIndexed ? " <- DIFFERS" : "", staleShared, staleShared ? " <- DIFFERS" : "",
			sameAlways ? "same" : "DIFFERS");
		return out;
	}

	void PortalViews::NoteHistory()
	{
		namespace History = Features::Portals::History;
		const void* graph = frame.valid ? frame.graph : nullptr;
		if (!graph || roomList.empty() || !camera.camera)
			return;
		auto& h = history;
		// The graph's description at the window's first walk and whenever its version or counts change.
		const std::uint32_t window = History::Window();
		const std::uint64_t signature = graphVersion * 0x100000001B3ull ^ (std::uint64_t(ListCount(graph, kGraphPortals)) << 40) ^
		                                (std::uint64_t(ListCount(graph, kGraphOccluders)) << 20) ^ sharedNodes.size() ^ (std::uint64_t(alwaysRenderList.size()) << 56) ^
		                                reinterpret_cast<std::uintptr_t>(graph);
		if (h.window != window || h.signature != signature) {
			History::NoteGraph(DescribeGraph(graph, h.window != window ? "the window's first walk" : "the graph changed"));
			h.window = window;
			h.signature = signature;
			h.bounds.clear();
			for (const void* room : roomList)
				if (room)
					h.bounds[room] = BoundOf(room);
		} else {
			// A room's world bound moved since it was described or last noted.
			for (std::size_t i = 0; i < roomList.size(); ++i) {
				const void* room = roomList[i];
				if (!room)
					continue;
				const auto now = BoundOf(room);
				auto& last = h.bounds[room];
				if (now != last) {
					History::NoteBoundChange(fmt::format("scene frame {}: room {} '{}' bound ({:.0f} {:.0f} {:.0f}) r {:.0f} -> ({:.0f} {:.0f} {:.0f}) r {:.0f}", frame.sceneFrame, i,
						NameOf(room), last[0], last[1], last[2], last[3], now[0], now[1], now[2], now[3]));
					last = now;
				}
			}
		}
		History::WalkRow row;
		row.sceneFrame = frame.sceneFrame;
		row.generation = mainContext ? mainContext->generation : 0;
		row.graphVersion = graphVersion;
		row.graph = graph;
		row.graphRooms = static_cast<std::uint32_t>(roomList.size());
		row.graphPortals = ListCount(graph, kGraphPortals);
		row.graphOccluders = ListCount(graph, kGraphOccluders);
		row.eye = { camera.eye.x, camera.eye.y, camera.eye.z };
		for (std::uint32_t r = 0; r < 3; ++r)
			row.forward[r] = At<float>(camera.camera, kCameraRotation + 4 * (3 * r));
		const auto indexOf = [&](const void* a_room) -> std::int32_t {
			if (roomIndex)
				if (const auto it = roomIndex->find(a_room); it != roomIndex->end())
					return static_cast<std::int32_t>(it->second);
			return -1;
		};
		row.cameraRoom = frame.cameraRoom ? indexOf(frame.cameraRoom) : -1;
		row.reached.reserve(frame.roomKeys.size());
		for (const void* room : frame.roomKeys)
			row.reached.push_back(indexOf(room));
		row.programReached.reserve(programFrame.roomKeys.size());
		for (const void* room : programFrame.roomKeys)
			row.programReached.push_back(indexOf(room));
		row.popped = static_cast<std::uint32_t>(frame.accumulated.size());
		row.unbound = frame.visibleUnbound;
		row.sharedNodes = static_cast<std::uint32_t>(sharedNodes.size());
		row.sharedReached = static_cast<std::uint32_t>(std::ranges::count_if(frame.sharedReached, [](std::uint8_t a_reached) { return a_reached != 0; }));
		row.engineWalk = Features::Portals::EngineWalkKept();
		row.programWords = mainContext ? static_cast<std::uint32_t>(mainContext->programs.size()) : 0;
		History::NoteWalk(std::move(row), mainContext);
	}
}
