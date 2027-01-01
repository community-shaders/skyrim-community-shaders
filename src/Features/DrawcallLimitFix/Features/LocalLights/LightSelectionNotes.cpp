// What the light selection adds to a capture: lights/lights.csv and lights/strict-lights.txt.

#include "Diagnostics/Capture/Rows.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Utils/Format.h"

#include <fmt/ranges.h>

#include <algorithm>
#include <span>
#include <utility>

namespace DCLF
{
	namespace
	{
		using ::Diagnostics::Capture::Rows;
		using Engine::At;

		Rows lightRows{ "lights/lights.csv",
			"scene_frame,light,name,kind,strict,this_graph,x,y,z,radius,fade,verdict,walk,walk_unbound,dclf_walk_rooms,engine_rooms,holding_rooms,"
			"engine_portals,slot,mask",
			"  Every shadow light candidate of every selection (game half): verdict and why, DCLF's walk, the engine's rooms before CS places a kept\n"
			"  light again, the rooms holding it, slot and mask index. Rooms are the portal graph's room indices, -1 for a room not in its list. A\n"
			"  strict light's walk uses the largest radius it has had, the engine the radius of the moment, so a flickering light's rooms can differ\n"
			"  with nothing wrong. The sun is in no room." };
		Rows strictRows{ "lights/strict-lights.txt",
			"Portal-strict active lights, at the window's first selection and at each change of their engine rooms.",
			"  Light Limit Fix lights a portal-strict light (BSLight +0x47) only in its engine rooms (+0xD8) and its portals' shared nodes, so a light\n"
			"  whose engine rooms do not hold it (NOT-HOLDING) lights nothing it should. holding: the graph's rooms whose multibound holds its\n"
			"  position." };

		using RoomIndices = std::vector<std::int32_t>;

		std::string RoomList(const RoomIndices& a_rooms) { return a_rooms.empty() ? "-" : fmt::format("{}", fmt::join(a_rooms, ";")); }

		const char* WalkName(std::uint32_t a_walk)
		{
			switch (a_walk) {
			case PortalViews::kLightUntouched:
				return "untouched";
			case PortalViews::kLightBounds:
				return "bounds";
			case PortalViews::kLightWalked:
				return "walked";
			case PortalViews::kLightNoGraph:
				return "no graph";
			default:
				return "?";
			}
		}

		/** @brief The scene node's graph and its rooms, read for one selection. */
		struct GraphRooms
		{
			const void* graph = nullptr;
			std::span<const void* const> rooms;

			explicit GraphRooms(const RE::ShadowSceneNode* a_node) :
				graph(a_node ? At<const void*>(a_node, PortalShapes::kSceneNodeGraph) : nullptr)
			{
				if (const auto* list = graph ? At<const void* const*>(graph, PortalShapes::kGraphRooms) : nullptr)
					rooms = { list, At<std::uint32_t>(graph, PortalShapes::kGraphRoomCount) };
			}
			/** @brief The room's index in the graph's list, or -1. */
			std::int32_t IndexOf(const void* a_room) const
			{
				const auto it = std::ranges::find(rooms, a_room);
				return it != rooms.end() ? static_cast<std::int32_t>(it - rooms.begin()) : -1;
			}
			RoomIndices Of(const RE::BSLight& a_light) const
			{
				RoomIndices out;
				for (const auto* room : a_light.rooms)
					out.push_back(IndexOf(room));
				return out;
			}
			/** @brief The rooms that hold a_point: BSMultiBoundRoom's vfunc 0x3F, QPointWithin. */
			RoomIndices Holding(const RE::NiPoint3& a_point) const
			{
				using QPointWithinFn = bool (*)(const void*, const RE::NiPoint3*);
				RoomIndices out;
				for (std::size_t i = 0; i < rooms.size(); ++i)
					if (rooms[i] && (*reinterpret_cast<QPointWithinFn const* const*>(rooms[i]))[0x3F](rooms[i], &a_point))
						out.push_back(static_cast<std::int32_t>(i));
				return out;
			}
		};

		/** @brief A light's columns up to fade, and those from the engine's rooms to its portals. */
		std::pair<std::string, std::string> LightColumns(const RE::BSLight& a_light, const char* a_kind, const GraphRooms& a_graph)
		{
			std::string name, holding = "-";
			RE::NiPoint3 at{};
			float radius = 0.0f, fade = 0.0f;
			if (const auto* niLight = a_light.light.get()) {
				name = niLight->name.c_str() ? niLight->name.c_str() : "";
				at = niLight->world.translate;
				const auto& data = const_cast<RE::NiLight*>(niLight)->GetLightRuntimeData();
				radius = data.radius.x;
				fade = data.fade;
				holding = RoomList(a_graph.Holding(at));
			}
			return { fmt::format("{},{},{},{},{},{:.0f},{:.0f},{:.0f},{:.0f},{:.2f}", fmt::ptr(&a_light), Util::CsvField(name), a_kind, a_light.portalStrict ? 1 : 0,
						 a_graph.graph && a_light.portalGraph == a_graph.graph ? 1 : 0, at.x, at.y, at.z, radius, fade),
				fmt::format("{},{},{}", RoomList(a_graph.Of(a_light)), holding, a_light.portals.size()) };
		}

		std::string MaskText(std::uint32_t a_mask) { return a_mask == 0xFF ? std::string() : std::to_string(a_mask); }

		/** @brief The plain portal-strict lights, which Light Limit Fix gates by their engine rooms: a line when a light's rooms change. */
		void NoteStrictLights(RE::ShadowSceneNode& a_node, const GraphRooms& a_graph, std::uint32_t a_sceneFrame)
		{
			static std::unordered_map<const void*, RoomIndices> last;  // of this window, by light: a key
			static std::uint32_t window = 0;
			if (std::exchange(window, Rows::Window()) != Rows::Window())
				last.clear();
			for (const auto& pointer : a_node.GetRuntimeData().activeLights) {
				const auto* light = pointer.get();
				if (!light || !light->portalStrict)
					continue;
				const auto engine = a_graph.Of(*light);
				const auto [known, added] = last.try_emplace(light, engine);
				if (!added && known->second == engine)
					continue;
				known->second = engine;
				std::string where;
				RoomIndices holding;
				const auto* niLight = light->light.get();
				if (niLight) {
					const auto& at = niLight->world.translate;
					holding = a_graph.Holding(at);
					where = fmt::format(" at ({:.0f} {:.0f} {:.0f}) r {:.0f}", at.x, at.y, at.z, const_cast<RE::NiLight*>(niLight)->GetLightRuntimeData().radius.x);
				}
				const bool none = !holding.empty() && std::ranges::find_first_of(holding, engine) == holding.end();
				strictRows.Add(fmt::format("scene frame {}{}: {} '{}'{}: engine rooms {}, portals {}, graph {}; holding {}{}", a_sceneFrame, added ? "" : " (changed)",
					fmt::ptr(light), niLight && niLight->name.c_str() ? niLight->name.c_str() : "", where, RoomList(engine), light->portals.size(),
					light->portalGraph == a_graph.graph ? "this" : "other", RoomList(holding), none ? " <- NOT-HOLDING" : ""));
			}
		}
	}

	void LightSelection::NoteHistory(const std::vector<Candidate>& a_candidates)
	{
		auto* node = Engine::Global<RE::ShadowSceneNode*>(Engine::Address::kShadowSceneNode);
		const GraphRooms graph(node);
		if (frame.sun) {
			const auto [light, rooms] = LightColumns(*frame.sun, "directional (sun)", graph);
			lightRows.Add(fmt::format("{},{},kept,{},0,-,{},0,{}", frame.sceneFrame, light, WalkName(PortalViews::kLightUntouched), rooms,
				MaskText(const_cast<RE::BSShadowLight*>(frame.sun)->GetRuntimeData().maskIndex)));
		}
		for (const auto& candidate : a_candidates) {
			auto* shadowLight = const_cast<RE::BSShadowLight*>(candidate.light);
			const auto [light, rooms] = LightColumns(*shadowLight, shadowLight->GetIsParabolicLight() ? "point" : "spot", graph);
			std::uint32_t walk = 0;
			bool unbound = false;
			RoomIndices walked;
			// A light not walked this selection still has its last walk's entry.
			if (const auto it = candidate.walked ? lightRooms.find(shadowLight) : lightRooms.end(); it != lightRooms.end()) {
				walk = it->second.walk;
				unbound = it->second.visibleUnbound;
				for (const void* room : it->second.rooms)
					walked.push_back(graph.IndexOf(room));
			}
			lightRows.Add(fmt::format("{},{},{},{},{},{},{},{},{}", frame.sceneFrame, light, candidate.verdict, WalkName(walk), unbound ? 1 : 0, RoomList(walked), rooms,
				candidate.kept ? std::to_string(candidate.slot) : std::string(), candidate.kept ? MaskText(shadowLight->GetRuntimeData().maskIndex) : std::string()));
		}
		if (node)
			NoteStrictLights(*node, graph, frame.sceneFrame);
	}
}
