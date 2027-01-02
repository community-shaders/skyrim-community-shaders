#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Utils/Zones.h"

#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/Features/Portals/StrictGates.h"
#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"

#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <Tracy/Tracy.hpp>
#include <algorithm>
#include <atomic>
#include <cstring>

namespace DCLF
{
	namespace
	{
		using namespace Engine;
		using namespace PortalShapes;

		/** @brief The scene's portal graph now, or null. Game thread. */
		const void* LiveGraph()
		{
			const auto* sceneNode = Global<const std::byte*>(Engine::Address::kShadowSceneNode);
			return sceneNode ? At<const void*>(sceneNode, kSceneNodeGraph) : nullptr;
		}

		/** @brief The room's vfunc 0x41: whether its bound meets a_bound. */
		bool RoomMeets(const void* a_room, const RE::NiBound& a_bound)
		{
			using Fn = std::uint32_t (*)(const void*, const RE::NiBound*);
			return (*reinterpret_cast<Fn const* const*>(a_room))[0x41](a_room, &a_bound) != 0;
		}
	}

	PortalViews& PortalViews::Get()
	{
		static PortalViews instance;
		return instance;
	}

	void PortalViews::Build()
	{
		// AE 13408 at the game camera, as the engine walks: its rooms answer the engine's questions (Main::IsRoomVisible, the camera's room)
		// and SharesRoom. The programs the frame culls with come from the render side's walk of the same copy at the drawn camera
		// (Portals::DrawnPrograms).
		DCLF_ZONE("CS.DCLF.PortalViews");
		walkThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
		const auto* sceneGraph = Global<const std::byte*>(Engine::Address::kWorldSceneGraph);
		const auto* camera = sceneGraph ? At<const std::byte*>(sceneGraph, 0x128) : nullptr;
		// Read before the graph, so one that ends after this is seen by the next build.
		const std::uint64_t ended = graphsEnded.load(std::memory_order_acquire);
		const void* live = LiveGraph();
		valid = camera && live;
		if (valid) {
			// The same address is a new graph's when any graph ended since.
			const bool newGraph = !graph || graph->graph != live || ended != graphEnded;
			graphEnded = ended;
			if (newGraph) {
				edgeFlags.clear();
				++graphSerial;
			}
			Index(Portals::GraphCopy::Take(live, std::move(edgeFlags)), newGraph);
			if (Features::Portals::History::Active())
				Features::Portals::History::NoteRooms(graphVersion, graph->rooms);
			walk.RunMain(*graph, camera, newGraph ? nullptr : mainCameraRoom);
			edgeFlags = walk.TakeEdgeFlags();
			const auto& reached = walk.Current();
			mainUnbound = reached.visibleUnbound;
			mainRooms = reached.accumulated;
			mainCameraRoom = reached.cameraRoom;
			nearPoint = reached.nearPoint;
		}
		PublishContext();
	}

	void PortalViews::Index(std::shared_ptr<const Portals::GraphCopy> a_next, bool a_newGraph)
	{
		// The drawn walk numbers its programs by the copy's room order, and ProgramsOf answers from roomIndex. A cell attach or detach adds
		// and removes rooms without a new graph.
		const auto last = std::exchange(graph, std::move(a_next));
		const auto& rooms = graph->rooms;
		const bool roomsChanged = a_newGraph || last->rooms != rooms;
		if (roomsChanged) {
			if (!a_newGraph) {
				// The old list's rooms that left it or now sit at another index: their roots were culled through another room's program.
				std::uint32_t moved = 0, removed = 0;
				for (std::size_t i = 0; i < last->rooms.size(); ++i) {
					if (!last->rooms[i])
						continue;
					const auto it = std::ranges::find(rooms, last->rooms[i]);
					if (it == rooms.end())
						++removed;
					else if (static_cast<std::size_t>(it - rooms.begin()) != i)
						++moved;
				}
				static std::uint32_t changes = 0;  // game thread
				if (++changes <= 16 || moved || removed)
					logger::info("[DCLF] portals: graph {} rooms changed without a new graph ({} -> {}; {} moved, {} removed); room index rebuilt", graph->graph,
						last->rooms.size(), rooms.size(), moved, removed);
			}
			// A new map: render sides may still read the last one through their tickets' contexts.
			auto index = std::make_shared<Portals::RoomIndex>();
			for (std::uint32_t i = 0; i < rooms.size(); ++i)
				if (rooms[i])
					index->emplace(rooms[i], i);
			roomIndex = std::move(index);
		}
		bool changed = roomsChanged;
		if (roomsChanged || last->shared != graph->shared) {
			auto programs = std::make_shared<Portals::RoomIndex>();
			const auto base = 1 + static_cast<std::uint32_t>(rooms.size());
			for (std::size_t k = 0; k < graph->shared.size(); ++k)
				programs->emplace(graph->shared[k].node, base + static_cast<std::uint32_t>(k));
			sharedPrograms = std::move(programs);
			changed = changed || !std::ranges::equal(last->shared, graph->shared, {}, &Portals::GraphCopy::Shared::node, &Portals::GraphCopy::Shared::node);
		}
		if (a_newGraph || last->alwaysRender != graph->alwaysRender) {
			auto set = std::make_shared<ankerl::unordered_dense::set<const void*>>();
			for (const void* child : graph->alwaysRender)
				if (child)
					set->insert(child);
			alwaysRender = std::move(set);
			changed = true;
		}
		if (changed)
			++graphVersion;
	}

	const void* PortalViews::CameraRoom(const void* a_previous) const
	{
		if (!valid)
			return nullptr;
		if (a_previous && roomIndex->contains(a_previous) && graph->RoomHolds(a_previous, nearPoint.data()))
			return a_previous;
		return mainCameraRoom;
	}

	void PortalViews::WalkLight(const void* a_light, LightRooms& a_rooms)
	{
		// AE 106342 for a shadow light (vfunc 0x18 true).
		const auto* niLight = At<const std::byte*>(a_light, kLightNiLight);
		a_rooms.walk = kLightUntouched;
		a_rooms.context.reset();
		lightFlagsPending = false;
		if (!valid || graph->rooms.empty()) {
			a_rooms.walk = kLightNoGraph;
			return;
		}
		if (!niLight)
			return;
		// AE 108285 (hidden, or faded out) and AE 108281 (on an object node) walk nothing.
		if ((At<std::uint32_t>(niLight, kNiLightFlags) & 1) || kLightWalkMinFade > At<float>(niLight, kNiLightFade) || At<const void*>(a_light, kLightObjectNode))
			return;
		const auto& world = *reinterpret_cast<const RE::NiTransform*>(niLight + kCameraRotation);
		const V position{ world.translate.x, world.translate.y, world.translate.z };
		const float radius = At<float>(niLight, kNiLightRadius);
		a_rooms.rooms.clear();
		if (!At<std::uint8_t>(a_light, kLightPortalStrict)) {
			// Not portal-strict: unbound space, and every room whose bound meets the light's sphere (AE 108279, AE 76118).
			a_rooms.visibleUnbound = true;
			const RE::NiBound bound{ { position.x, position.y, position.z }, radius };
			// The engine's test, so on its own rooms, which may have changed since the copy.
			const void* live = LiveGraph();
			const auto* rooms = live ? At<const void* const*>(live, kGraphRooms) : nullptr;
			const std::uint32_t count = rooms ? At<std::uint32_t>(live, kGraphRoomCount) : 0;
			for (std::uint32_t i = 0; i < count; ++i)
				if (const void* room = rooms[i]; room && RoomMeets(room, bound) && std::ranges::find(a_rooms.rooms, room) == a_rooms.rooms.end())
					a_rooms.rooms.push_back(room);
			a_rooms.walk = kLightBounds;
			return;
		}
		a_rooms.reach = std::max(a_rooms.reach, radius);
		// The light's room process camera (+0x128 -> +0x18). Before the engine has made one, use what AE 106400 would, the NiCamera
		// constructor's (AE 70624, then AE 70641 at identity).
		std::array<std::byte, 0x188> camera{};
		auto* bytes = camera.data();
		const auto* lightProcess = At<const std::byte*>(a_light, kLightProcess);
		const auto* processCamera = lightProcess ? At<const std::byte*>(lightProcess, kProcessCamera) : nullptr;
		if (processCamera) {
			std::memcpy(bytes + kCameraWorldToCam, processCamera + kCameraWorldToCam, 0x40);
			std::memcpy(bytes + kCameraFrustum, processCamera + kCameraFrustum, 0x1C);
			std::memcpy(bytes + kCameraViewport, processCamera + kCameraViewport, 0x10);
		} else {
			std::memcpy(bytes + kCameraWorldToCam, kLightWorldToCam, sizeof(kLightWorldToCam));
			std::memcpy(bytes + kCameraFrustum, kLightFrustum, sizeof(kLightFrustum));
			bytes[kCameraFrustum + 0x18] = std::byte{ 0 };
			std::memcpy(bytes + kCameraViewport, kLightViewport, sizeof(kLightViewport));
		}
		std::memcpy(bytes + kCameraRotation, &world.rotate, sizeof(world.rotate));
		std::memcpy(bytes + kCameraEye, &world.translate, sizeof(world.translate));
		const auto& r = world.rotate.entry;
		// AE 108602: the plane through the light along its camera's forward (the rotation's first column).
		const PortalWalk::Sphere sphere{ position, a_rooms.reach, { r[0][0], r[1][0], r[2][0], (position.y * r[1][0] + r[0][0] * position.x) + position.z * r[2][0] },
			lightProcess && At<std::uint64_t>(lightProcess, kProcessBackAccumulator) != 0 };
		walk.RunLight(bytes, sphere, edgeFlags, a_rooms.roomGraph == graphSerial ? a_rooms.room : nullptr);
		const auto& reached = walk.Current();
		a_rooms.room = reached.cameraRoom;
		a_rooms.roomGraph = graphSerial;
		a_rooms.visibleUnbound = reached.visibleUnbound;
		a_rooms.rooms = reached.accumulated;
		a_rooms.walk = kLightWalked;
		auto context = std::make_shared<Portals::Context>();
		context->generation = ++contextGeneration;
		context->roomsGeneration = graphVersion;
		walk.EncodeLight(context->programs);
		context->sharedNodes.assign(reached.crossed.begin(), reached.crossed.end());
		// A strict point process starts in mode 4, not the main list process's mode 0.
		if (context->programs[kPortalSetBytes / 4])
			context->programs[kPortalHeaderBytes / 4 + 6] = 4;
		a_rooms.context = std::move(context);
		lightFlagsPending = true;
	}

	void PortalViews::CommitLightWalk()
	{
		if (std::exchange(lightFlagsPending, false))
			edgeFlags = walk.TakeEdgeFlags();
	}

	bool PortalViews::SharesRoom(const LightRooms& a_light) const
	{
		if (a_light.visibleUnbound && mainUnbound)
			return true;
		for (const void* room : a_light.rooms)
			if (std::find(mainRooms.begin(), mainRooms.end(), room) != mainRooms.end())
				return true;
		return false;
	}

	int PortalViews::Visible(std::span<const std::uint32_t> a_words, std::uint32_t a_program, const float a_centre[3], float a_radius, std::uint32_t a_nodeFlags,
		std::string& a_why)
	{
		using PortalModel::Reason;
		const auto verdict = PortalModel::Visible(a_words, a_program, a_centre, a_radius, a_nodeFlags);
		a_why = [&]() -> std::string {
			switch (verdict.reason) {
			case Reason::kNoProgram:
				return "no program";
			case Reason::kZeroRadius:
				return "zero radius";
			case Reason::kNotReached:
				return fmt::format("program {} not reached", a_program);
			case Reason::kCullMode2:
				return "cull mode 2";
			case Reason::kAlways:
				return "always";
			case Reason::kPreprocessed:
				return "preprocessed";
			case Reason::kViewPlane:
				return fmt::format("view plane {}", verdict.detail);
			case Reason::kView:
				return "view";
			case Reason::kAccepted:
				return fmt::format("program {} accepted at op {}", a_program, verdict.detail);
			case Reason::kRejected:
				return fmt::format("program {} rejected at op {}", a_program, verdict.detail);
			}
			return {};
		}();
		return verdict.visible;
	}

	void PortalViews::NoteWalkRead() const
	{
		const auto walker = walkThread.load(std::memory_order_relaxed);
		if (walker == std::thread::id{} || walker == std::this_thread::get_id())
			return;
		static std::atomic<bool> logged{ false };
		if (!logged.exchange(true, std::memory_order_relaxed))
			logger::error(
				"[DCLF] portals: the main walk's context read on another thread than its walk's, which rewrites it meanwhile; only the render owner "
				"and the walk's thread may read it");
	}

	const Portals::Context* PortalViews::FrameContext() const
	{
		if (!Scene::FrameView::InGameHalf() && ::FrameAnchors::IsRenderOwner())
			return static_cast<const Portals::Context*>(TicketPartOf(TicketPart::Portals));
		NoteWalkRead();
		return mainContext.get();
	}

	std::uint64_t PortalViews::ProgramsVersion() const
	{
		const auto* context = FrameContext();
		// A capture's window counts too: its first judge asks every root again, for roots.txt.
		return (ScenePublish::GatesVersion() + Features::Portals::History::Window()) * 0x9E3779B97F4A7C15ull ^ (context ? context->roomsGeneration : 0u);
	}

	void PortalViews::ProgramsOf(std::span<const void* const> a_nodes, std::span<std::uint32_t> a_out) const
	{
		const auto* context = FrameContext();
		if (!context || !context->rooms) {
			std::fill(a_out.begin(), a_out.end(), kPortalNoProgram);
			return;
		}
		// The nearest room or portal shared node decides: each installs its own frustum for its children.
		const auto test = [](const void* a_context, const void* a_node) -> std::uint32_t {
			const auto& c = *static_cast<const Portals::Context*>(a_context);
			if (const auto it = c.rooms->find(a_node); it != c.rooms->end())
				return 1 + it->second;
			if (c.sharedPrograms)
				if (const auto it = c.sharedPrograms->find(a_node); it != c.sharedPrograms->end())
					return it->second;
			return ScenePublish::kNoGateHit;
		};
		thread_local std::vector<ScenePublish::NearestGate> answers;
		answers.resize(a_nodes.size());
		ScenePublish::NearestGatesOf(a_nodes, test, context, answers);
		for (std::size_t i = 0; i < a_nodes.size(); ++i) {
			const auto& answer = answers[i];
			using ScenePublish::ChainState;
			if (answer.state == ChainState::Unknown && a_nodes[i]) {
				// No record: counted and named there.
				thread_local ScenePublish::GateFacts facts;
				static_cast<void>(Portals::GateFactsOf(a_nodes[i], facts));
			}
			if (answer.state != ChainState::Known && answer.state != ChainState::OutOfWorld)
				a_out[i] = kPortalNoProgram;
			else if (answer.hit != ScenePublish::kNoGateHit)
				a_out[i] = answer.hit;
			else
				a_out[i] = context->alwaysRender && context->alwaysRender->contains(answer.top) ? context->alwaysRenderProgram : 0;
		}
	}

	std::uint32_t PortalViews::ProgramOfRoom(const void* a_room) const
	{
		const auto* context = FrameContext();
		const auto* rooms = context ? context->rooms.get() : nullptr;
		if (!rooms)
			return kPortalNoProgram;
		const auto it = rooms->find(a_room);
		return it != rooms->end() ? 1 + it->second : kPortalNoProgram;
	}

	std::optional<bool> PortalViews::RoomVisible(const void* a_node) const
	{
		const auto context = published.Read();
		if (!context)
			return std::nullopt;
		if (!a_node || !context->graph)
			return true;
		if (const auto it = context->rooms->find(a_node); it != context->rooms->end())
			return context->roomReached[it->second] != 0;
		if (const auto it = context->sharedPrograms->find(a_node); it != context->sharedPrograms->end())
			return context->sharedVisible[it->second - 1 - context->roomReached.size()] != 0;
		return true;
	}

	void PortalViews::PublishContext()
	{
		auto context = std::make_shared<Portals::Context>();
		context->generation = ++contextGeneration;
		context->roomsGeneration = graphVersion;
		context->rooms = roomIndex;
		context->sharedPrograms = sharedPrograms;
		context->alwaysRender = alwaysRender;
		if (valid) {
			context->graph = graph;
			context->cameraRoom = mainCameraRoom;
			context->alwaysRenderProgram = 1 + static_cast<std::uint32_t>(graph->rooms.size() + graph->shared.size());
			const auto& reached = walk.Current();
			// The visibility map's: the walk's rooms and crossed portals' shared nodes, then every portal of each popped room, as
			// DrawWorld_BuildSceneLists adds them. A shared node is held if its portal's entrance or exit room is.
			context->roomReached.assign(graph->rooms.size(), 0);
			for (const void* room : reached.roomKeys)
				if (const auto it = roomIndex->find(room); it != roomIndex->end())
					context->roomReached[it->second] = 1;
			context->sharedVisible.assign(graph->shared.size(), 0);
			for (std::size_t k = 0; k < graph->shared.size(); ++k) {
				const auto& [node, rooms] = graph->shared[k];
				context->sharedVisible[k] = reached.crossed.contains(node) ||
				                            std::ranges::any_of(rooms, [&](const void* a_room) { return a_room && std::ranges::contains(reached.roomKeys, a_room); });
			}
			const auto base = 1 + static_cast<std::uint32_t>(graph->rooms.size());
			for (const void* room : reached.accumulated)
				for (const void* portal : graph->List(room, kRoomPortals)) {
					const void* node = portal ? At<const void*>(graph->Bytes(portal), kPortalShared) : nullptr;
					if (const auto it = sharedPrograms->find(node); it != sharedPrograms->end())
						context->sharedVisible[it->second - base] = 1;
				}
		}
		mainContext = std::move(context);
		published.Publish(mainContext);
	}
}
