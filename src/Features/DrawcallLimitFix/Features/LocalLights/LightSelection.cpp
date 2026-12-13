// The CalculateActiveShadowCasterLights detour and DCLF's port of its light selection. Render thread.

#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalContextAtlas.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ShadowViews.h"
#include "Features/DrawcallLimitFix/Core/Handoff/ShadowViews.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"

#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"

#include "State.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <cmath>

namespace DCLF
{
	namespace
	{
		using Engine::At;
		using Engine::Global;

		constexpr Engine::Offset kCalculateActive{ { 107137 }, { 100419 } };  // CalculateActiveShadowCasterLights
		constexpr std::size_t kPortalEntry = 0x30190;                         // A culling process's portal-graph entry.
		constexpr std::size_t kShadowMapCount = 0x140;                        // BSShadowLight's descriptors in use.
		constexpr std::uint32_t kMaxLights = LightSelection::kMaxLights;

		// Port of vfunc 0x10 (BSShadowFrustumLight 0x14151ac50, BSShadowParabolicLight 0x14151b620). Directional lights always pass.
		bool Visible(const RE::BSShadowLight& a_light, const RE::NiCamera& a_camera, const ShadowCameras::Planes& a_cameraPlanes)
		{
			auto& light = const_cast<RE::BSShadowLight&>(a_light);
			const auto* niLight = light.light.get();
			if (light.GetIsDirectionalLight())
				return true;
			if (!niLight || (niLight->GetFlags().underlying() & 1))
				return false;
			const bool frustum = light.GetIsFrustumLight();
			if (!frustum && !light.GetIsParabolicLight())
				return false;
			const auto& position = niLight->world.translate;
			const float radius = const_cast<RE::NiLight*>(niLight)->GetLightRuntimeData().radius.x;
			bool visible;
			if (frustum) {
				const auto& descriptors = light.GetRuntimeData().shadowmapDescriptors;
				const auto* camera = descriptors.empty() ? nullptr : descriptors[0].camera.get();
				visible = camera && ShadowCameras::FrustaIntersect(a_camera, *camera);
			} else {
				const float centre[3] = { position.x, position.y, position.z };
				visible = ShadowCameras::SphereInside(centre, radius, a_cameraPlanes);
			}
			if (visible && light.lodFade && ShadowCameras::LodFaded(a_camera, position, radius, frustum))
				visible = false;
			return visible;
		}

		RE::ShadowSceneNode* SceneNode() { return Global<RE::ShadowSceneNode*>(Engine::Address::kShadowSceneNode); }
		const RE::NiCamera* WorldCamera()
		{
			const auto* graph = Global<const std::byte*>(Engine::Address::kWorldSceneGraph);
			return graph ? At<const RE::NiCamera*>(graph, 0x128) : nullptr;
		}

		/** @brief A room's index in the graph's room list, or -1. */
		std::int32_t RoomIndexIn(const void* a_graph, const void* a_room)
		{
			const auto* rooms = At<const void* const*>(a_graph, PortalShapes::kGraphRooms);
			const std::uint32_t count = rooms ? At<std::uint32_t>(a_graph, PortalShapes::kGraphRoomCount) : 0;
			for (std::uint32_t i = 0; i < count; ++i)
				if (rooms[i] == a_room)
					return static_cast<std::int32_t>(i);
			return -1;
		}

		std::string RoomSetText(std::vector<std::int32_t> a_indices)
		{
			std::ranges::sort(a_indices);
			std::string out;
			for (const auto index : a_indices)
				out += fmt::format("{}{}", out.empty() ? "" : ",", index);
			return out.empty() ? std::string("-") : out;
		}

		// BSMultiBoundRoom::QPointWithin, vfunc 0x3F.
		using QPointWithinFn = bool (*)(const void*, const RE::NiPoint3*);

		/** @brief The light rooms probe's memory: when each light was first seen, and the graph then. */
		struct LightRoomsProbe
		{
			struct Seen
			{
				std::uint32_t selection = 0;
				std::uint32_t graphRooms = 0;
				std::uint32_t engineRooms = 0;
			};
			std::unordered_map<const void*, Seen> seen;
			std::uint32_t selections = 0;
		};
	}

	void LightSelection::ProbeLightRooms(bool a_native)
	{
		// CS_DCLF_PORTAL_DUMP set: at the 30th selection in a graph with rooms and every 300th, each strict or shadow light's rooms as
		// the engine last placed it (BSLight +0xD8, which Light Limit Fix's room flags read), the rooms holding its position and, for a
		// walked shadow light, DCLF's walk. The engine places a kept shadow light again every frame in CalculateActiveShadowCasterLights
		// (UpdateLight, AE 0x1414cc7c9); native's selection does not.
		static const bool on = [] {
			const auto& value = RegisteredSwitchValue("CS_DCLF_PORTAL_DUMP");
			return !value.empty() && value != "0";
		}();
		if (!on)
			return;
		static LightRoomsProbe probe;
		auto* node = SceneNode();
		const void* graph = node ? At<const void*>(node, PortalShapes::kSceneNodeGraph) : nullptr;
		const std::uint32_t graphRooms = graph ? At<std::uint32_t>(graph, PortalShapes::kGraphRoomCount) : 0;
		if (!graphRooms) {
			probe.seen.clear();
			probe.selections = 0;
			return;
		}
		++probe.selections;
		auto& runtime = node->GetRuntimeData();
		const auto first = [&](const RE::BSLight* a_light) {
			if (const auto [it, added] = probe.seen.try_emplace(a_light); added)
				it->second = { probe.selections, graphRooms, a_light->rooms.size() };
		};
		for (const auto& pointer : runtime.activeShadowLights)
			if (pointer)
				first(pointer.get());
		for (const auto& pointer : runtime.activeLights)
			if (pointer)
				first(pointer.get());
		if (probe.selections != 30 && probe.selections % 300 != 0)
			return;
		const auto* rooms = At<const void* const*>(graph, PortalShapes::kGraphRooms);
		std::uint32_t lines = 0, differs = 0;
		const auto describe = [&](const RE::BSLight* a_light, bool a_shadow) {
			auto* niLight = a_light->light.get();
			if (!niLight || (!a_shadow && !a_light->portalStrict))
				return;
			const auto at = niLight->world.translate;
			std::vector<std::int32_t> engine, holding, walked;
			for (const auto* room : a_light->rooms)
				engine.push_back(RoomIndexIn(graph, room));
			for (std::uint32_t i = 0; i < graphRooms; ++i)
				if (rooms[i] && (*reinterpret_cast<QPointWithinFn const* const*>(rooms[i]))[0x3F](rooms[i], &at))
					holding.push_back(static_cast<std::int32_t>(i));
			std::string walk = "not a shadow light";
			bool differ = false;
			if (a_shadow) {
				const auto* shadow = static_cast<const RE::BSShadowLight*>(a_light);
				const auto it = lightRooms.find(shadow);
				if (it == lightRooms.end() || (it->second.walk != PortalViews::kLightWalked && it->second.walk != PortalViews::kLightBounds)) {
					walk = it == lightRooms.end() ? std::string("never walked") : fmt::format("walk kind {}", it->second.walk);
				} else {
					for (const void* room : it->second.rooms)
						walked.push_back(RoomIndexIn(graph, room));
					auto sortedEngine = engine, sortedWalk = walked;
					std::ranges::sort(sortedEngine);
					std::ranges::sort(sortedWalk);
					differ = sortedEngine != sortedWalk;
					const auto verdict = roomVerdicts.find(shadow);
					walk = fmt::format("DCLF walk {} unbound {} shares {}", RoomSetText(walked), it->second.visibleUnbound,
						verdict == roomVerdicts.end() ? "?" : verdict->second ? "yes" :
																				"no");
				}
				differ = differ || engine.empty();
			} else if (!holding.empty() && std::ranges::none_of(holding, [&](std::int32_t a_room) { return std::ranges::find(engine, a_room) != engine.end(); })) {
				differ = true;
			}
			differs += differ ? 1 : 0;
			const auto seen = probe.seen[a_light];
			const char* name = niLight->name.c_str();
			const auto& data = niLight->GetLightRuntimeData();
			logger::info(
				"[DCLF] light rooms {}: {} {} '{}' at ({:.0f} {:.0f} {:.0f}) r {:.0f} strict {} fade {:.2f}: engine rooms {} portals {} graph {}; "
				"holding {}; {}; first seen at selection {} with {} graph rooms, {} engine rooms{}",
				probe.selections, a_shadow ? "shadow" : "plain", fmt::ptr(a_light), name ? name : "", at.x, at.y, at.z, data.radius.x, a_light->portalStrict,
				data.fade, RoomSetText(engine), a_light->portals.size(), a_light->portalGraph == graph ? "this" : "other", RoomSetText(holding), walk,
				seen.selection, seen.graphRooms, seen.engineRooms, differ ? " <- DIFFERS" : "");
			++lines;
		};
		for (const auto& pointer : runtime.activeShadowLights)
			if (pointer)
				describe(pointer.get(), true);
		for (const auto& pointer : runtime.activeLights)
			if (pointer)
				describe(pointer.get(), false);
		logger::info("[DCLF] light rooms {}: {} lights, {} differ; graph {} rooms; native {}", probe.selections, lines, differs, graphRooms, a_native);
	}

	void LightSelection::NoteFirstSeen(const RE::BSTArray<RE::NiPointer<RE::BSShadowLight>>& a_lights)
	{
		// The graph timeline's shadow lights: each one's first selection in a graph, with the graph's rooms and the engine's rooms
		// for it then. A light added before the graph had rooms is not placed in any.
		auto* node = SceneNode();
		const void* graph = node ? At<const void*>(node, PortalShapes::kSceneNodeGraph) : nullptr;
		if (graph != firstSeen.graph) {
			firstSeen.graph = graph;
			firstSeen.lights.clear();
		}
		if (!graph || firstSeen.lights.size() >= 512)
			return;
		const std::uint32_t graphRooms = At<std::uint32_t>(graph, PortalShapes::kGraphRoomCount);
		for (const auto& pointer : a_lights) {
			const auto* light = pointer.get();
			if (!light || !firstSeen.lights.insert(light).second)
				continue;
			const auto* niLight = light->light.get();
			const char* name = niLight ? niLight->name.c_str() : nullptr;
			Features::Portals::History::NoteTimeline(Scene::FrameView::Get().SceneStep(),
				fmt::format("shadow light {} '{}' strict {} first a candidate in graph {}: graph rooms {}, its engine rooms {} ({}), portals {}", fmt::ptr(light),
					name ? name : "", light->portalStrict, graph, graphRooms, light->rooms.size(), RoomSetText(Features::Portals::History::EngineRooms(light)),
					light->portals.size()));
		}
	}

	void LightSelection::NoteHistory(const std::vector<Candidate>& a_candidates)
	{
		namespace History = Features::Portals::History;
		auto* node = SceneNode();
		const void* graph = node ? At<const void*>(node, PortalShapes::kSceneNodeGraph) : nullptr;
		std::vector<History::LightRow> rows;
		rows.reserve(a_candidates.size() + 1);
		const auto base = [&](const RE::BSLight* a_light, const char* a_kind) {
			History::LightRow row;
			row.sceneFrame = frame.sceneFrame;
			row.selection = frame.selections;
			row.light = a_light;
			row.kind = a_kind;
			if (const auto* niLight = a_light->light.get()) {
				row.name = niLight->name.c_str() ? niLight->name.c_str() : "";
				const auto& at = niLight->world.translate;
				row.position = { at.x, at.y, at.z };
				const auto& data = const_cast<RE::NiLight*>(niLight)->GetLightRuntimeData();
				row.radius = data.radius.x;
				row.fade = data.fade;
				row.holding = History::HoldingRooms(at);
			}
			row.strict = a_light->portalStrict;
			row.thisGraph = graph && a_light->portalGraph == graph;
			row.engine = History::EngineRooms(a_light);
			row.portals = a_light->portals.size();
			return row;
		};
		if (frame.sun) {
			auto row = base(frame.sun, "directional (sun)");
			row.verdict = "kept";
			row.maskIndex = const_cast<RE::BSShadowLight*>(frame.sun)->GetRuntimeData().maskIndex;
			rows.push_back(std::move(row));
		}
		const auto indexOf = [&](const void* a_room) { return RoomIndexIn(graph, a_room); };
		for (const auto& candidate : a_candidates) {
			auto* light = const_cast<RE::BSShadowLight*>(candidate.light);
			auto row = base(light, light->GetIsParabolicLight() ? "point" : light->GetIsFrustumLight() ? "spot" :
																		light->GetIsDirectionalLight() ? "directional" :
																										 "?");
			row.verdict = candidate.verdict;
			// A light not walked this selection keeps its last walk's entry: only a walked one's rooms are this frame's.
			if (candidate.walked) {
				if (const auto it = lightRooms.find(light); it != lightRooms.end()) {
					row.walk = it->second.walk;
					row.walkUnbound = it->second.visibleUnbound;
					for (const void* room : it->second.rooms)
						row.walked.push_back(indexOf(room));
				}
			}
			if (candidate.kept) {
				row.slot = candidate.slot;
				row.maskIndex = light->GetRuntimeData().maskIndex;
			}
			rows.push_back(std::move(row));
		}
		History::NoteSelection(std::move(rows));
		// The plain portal-strict lights, whose engine rooms Light Limit Fix gates them by: a line when a light's rooms change.
		if (!node)
			return;
		for (const auto& pointer : node->GetRuntimeData().activeLights) {
			const auto* light = pointer.get();
			if (!light || !light->portalStrict)
				continue;
			auto engine = History::EngineRooms(light);
			if (!History::StrictLightChanged(light, engine))
				continue;
			const auto* niLight = light->light.get();
			std::string line = fmt::format("plain {} '{}'", fmt::ptr(light), niLight && niLight->name.c_str() ? niLight->name.c_str() : "");
			std::vector<std::int32_t> holding;
			if (niLight) {
				const auto& at = niLight->world.translate;
				holding = History::HoldingRooms(at);
				line += fmt::format(" at ({:.0f} {:.0f} {:.0f}) r {:.0f}", at.x, at.y, at.z, const_cast<RE::NiLight*>(niLight)->GetLightRuntimeData().radius.x);
			}
			const bool none = !holding.empty() && std::ranges::none_of(holding, [&](std::int32_t a_room) { return std::ranges::find(engine, a_room) != engine.end(); });
			line += fmt::format(": engine rooms {}, portals {}, graph {}; holding {}{}", RoomSetText(engine), light->portals.size(),
				light->portalGraph == graph ? "this" : "other", RoomSetText(holding), none ? " <- NOT-HOLDING" : "");
			History::NoteStrictLight(light, frame.sceneFrame, std::move(engine), std::move(line));
		}
	}

	LightSelection& LightSelection::Get()
	{
		static LightSelection instance;
		return instance;
	}

	bool LightSelection::SharesRoomWithCamera(const RE::BSShadowLight* a_light)
	{
		// The first check is the engine's own. Then compare the light's rooms from this frame's walk with the camera's.
		auto* light = const_cast<RE::BSShadowLight*>(a_light);
		const auto& descriptors = light->GetRuntimeData().shadowmapDescriptors;
		const auto* process = descriptors.empty() ? nullptr : descriptors[0].cullingProcess;
		if (!process || !At<const void*>(process, kPortalEntry))
			return false;
		auto& portals = PortalViews::Get();
		auto& rooms = lightRooms[a_light];
		portals.WalkLight(a_light, rooms);
		const bool shares = portals.SharesRoom(rooms);
		roomVerdicts[a_light] = shares;
		return shares;
	}

	const LightSelection::Frame* LightSelection::Current(std::uint32_t a_sceneFrame) const
	{
		if (const auto* boards = Features::Shadows::Native::AdoptedBoards())
			return static_cast<const Frame*>(boards->selection.get());
		return frame.valid && frame.sceneFrame == a_sceneFrame ? &frame : nullptr;
	}

	void LightSelection::SelectNative()
	{
		Select(true);
	}

	void LightSelection::Select(bool a_native)
	{
		// Invalidate first, so an early return leaves no light views this frame.
		ShadowViews::LightSlots().Invalidate();
		const std::uint32_t sceneFrame = Scene::FrameView::Get().SceneStep();
		std::vector<FrameLight> frameLights = frame.sceneFrame == sceneFrame ? std::move(frame.frameLights) : std::vector<FrameLight>{};
		const std::uint32_t selections = frame.sceneFrame == sceneFrame ? frame.selections + 1 : 1;
		frame = {};
		frame.sceneFrame = sceneFrame;
		frame.selections = selections;
		frame.frameLights = std::move(frameLights);
		auto* node = SceneNode();
		const auto* camera = WorldCamera();
		if (!node || !camera)
			return;
		auto& runtime = node->GetRuntimeData();
		std::uint32_t kept = 0, slot = 0, mask = 0;
		// focusFound mirrors the engine's 0x14338c912.
		const bool focusOn = Global<std::uint8_t>(Engine::Address::kFocusShadows) != 0 && Global<std::uint32_t>(Engine::Address::kFocusTargetCount) != 0;
		bool focusFound = false;
		if (!Global<std::uint8_t>(Engine::Address::kSunOff) && runtime.sunShadowDirLight) {
			frame.sun = runtime.sunShadowDirLight;
			frame.sunSlots = At<std::uint32_t>(frame.sun, kShadowMapCount);
			frame.slots.assign(frame.sunSlots, frame.sun);
			kept = 1;
			slot = frame.sunSlots;
			mask = 1;
			focusFlags[frame.sun] = focusOn;
			if (focusOn) {
				focusFound = true;
				lastFocusHost = nullptr;
			}
		}
		// Last frame's host keeps the role while it is a candidate. This copies the engine's loop exactly, odd as it is.
		if (focusOn && !focusFound && !runtime.activeShadowLights.empty()) {
			for (const auto& pointer : runtime.activeShadowLights) {
				if (const auto* light = pointer.get()) {
					focusFound = light == lastFocusHost && !focusFound;
					focusFlags[light] = focusFound;
					if (a_native)
						const_cast<RE::BSShadowLight*>(light)->GetRuntimeData().drawFocusShadows = focusFound;
				}
			}
		}
		lastFocusHost = nullptr;
		roomVerdicts.clear();
		ShadowCameras::Planes cameraPlanes;
		ShadowCameras::FrustumPlanes(const_cast<RE::NiCamera*>(camera)->GetRuntimeData2().viewFrustum, camera->world, cameraPlanes);
		// The capture's portal history: each candidate's verdict, in the engine's order.
		const bool history = Features::Portals::History::Active();
		std::vector<Candidate> noted;
		NoteFirstSeen(runtime.activeShadowLights);
		// A light that passed the tests: the engine walks it here (FUN_1414a2530) and leaves the walk's edge flags on the shapes.
		const auto keepLight = [&](const RE::BSShadowLight* light, std::uint32_t a_order, bool a_seen) {
			PortalViews::Get().CommitLightWalk();
			const auto& rooms = lightRooms.at(light);
			frame.locals.push_back({ light, slot, mask, rooms.context, ~0u, rooms.walk, a_order, a_seen });
			// Without a host yet, the first directional or spot light takes the role.
			{
				auto& flag = focusFlags[light];
				auto* candidate = const_cast<RE::BSShadowLight*>(light);
				if (flag || (!focusFound && (candidate->GetIsDirectionalLight() || candidate->GetIsFrustumLight()))) {
					flag = true;
					focusFound = true;
					lastFocusHost = light;
					if (a_native)
						Features::Shadows::Native::FocusHost(*candidate, *camera);
				}
			}
			if (a_native)
				Features::Shadows::Native::KeepLocal(*const_cast<RE::BSShadowLight*>(light), *camera, kept);
			// The engine writes the light into one slot but its Accumulate takes one per hemisphere or cascade.
			// The extra slots keep stale contents, so they are null here.
			auto* shadowLight = const_cast<RE::BSShadowLight*>(light);
			const std::uint32_t maps = At<std::uint32_t>(light, kShadowMapCount);
			const std::uint32_t taken = shadowLight->GetIsParabolicLight() ? (maps == 2 ? 2u : 1u) : shadowLight->GetIsDirectionalLight() ? maps :
			                                                                                                                                1u;
			frame.slots.push_back(light);
			frame.slots.resize(frame.slots.size() + (taken ? taken - 1 : 0), nullptr);
			slot += taken;
			++mask;
			++kept;
		};
		// Native's game half keeps candidates for the render side (see the class comment). Elsewhere the engine's loop.
		frame.candidates = a_native && Scene::FrameView::InGameHalf();
		if (!frame.candidates) {
			std::uint32_t order = 0;
			for (const auto& pointer : runtime.activeShadowLights) {
				const auto* light = pointer.get();
				const std::uint32_t index = order++;
				if (!light)
					continue;
				// Native mode does the engine's UpdateCamera itself (its result is the visibility) and releases a light it does not keep.
				const bool underLimit = kept < kMaxLights;
				const bool visible = underLimit &&
				                     (a_native ? Features::Shadows::Native::UpdateLightCamera(*const_cast<RE::BSShadowLight*>(light), *camera) : Visible(*light, *camera, cameraPlanes));
				const bool shares = visible && SharesRoomWithCamera(light);
				if (history)
					noted.push_back({ light, !underLimit ? "past the limit" : !visible ? "not visible" :
																		  !shares      ? "no room shared" :
																						 "kept",
						visible, shares, slot, index });
				if (!shares) {
					if (a_native)
						Features::Shadows::Native::ReleaseLight(*const_cast<RE::BSShadowLight*>(light));
					continue;
				}
				keepLight(light, index, true);
			}
		} else {
			struct Weighed
			{
				const RE::BSShadowLight* light = nullptr;
				std::uint32_t order = 0;
				bool seen = false;     // the game camera sees it
				float offView = 0.0f;  // radians between the game camera's view direction and the light's sphere
			};
			const auto& r = camera->world.rotate.entry;
			const auto& eye = camera->world.translate;
			const float forward[3] = { r[0][0], r[1][0], r[2][0] };
			std::vector<Weighed> candidates;
			std::uint32_t order = 0;
			for (const auto& pointer : runtime.activeShadowLights) {
				const auto* light = pointer.get();
				const std::uint32_t index = order++;
				if (!light)
					continue;
				auto* shadowLight = const_cast<RE::BSShadowLight*>(light);
				bool seen = false;
				if (!Features::Shadows::Native::UpdateLightCamera(*shadowLight, *camera, &seen)) {
					if (history)
						noted.push_back({ light, "failed its own tests", false, false, 0, index });
					Features::Shadows::Native::ReleaseLight(*shadowLight);
					continue;
				}
				float offView = 0.0f;
				if (const auto* niLight = light->light.get(); niLight && !seen) {
					const auto& p = niLight->world.translate;
					const float d[3] = { p.x - eye.x, p.y - eye.y, p.z - eye.z };
					const float distance = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
					const float radius = const_cast<RE::NiLight*>(niLight)->GetLightRuntimeData().radius.x;
					if (distance > radius && distance > 0.0f) {
						const float cosine = std::clamp((d[0] * forward[0] + d[1] * forward[1] + d[2] * forward[2]) / distance, -1.0f, 1.0f);
						offView = std::max(0.0f, std::acos(cosine) - std::asin(radius / distance));
					}
				}
				candidates.push_back({ light, index, seen, offView });
			}
			std::ranges::stable_sort(candidates, [](const Weighed& a_left, const Weighed& a_right) {
				return a_left.seen != a_right.seen ? a_left.seen : a_left.offView < a_right.offView;
			});
			static const bool stats = ::Switches::On("CS_DCLF_STATS");
			for (const auto& candidate : candidates) {
				auto* shadowLight = const_cast<RE::BSShadowLight*>(candidate.light);
				const bool underLimit = kept < LightSelection::kMaxCandidates;
				const bool shares = underLimit && SharesRoomWithCamera(candidate.light);
				if (history)
					noted.push_back({ candidate.light, !underLimit ? "past the candidates' limit" : !shares    ? "no room shared" :
																								candidate.seen ? "kept as a candidate (seen)" :
																												 "kept as a candidate (unseen)",
						underLimit, shares, slot, candidate.order });
				if (!shares) {
					if (stats && kept >= LightSelection::kMaxCandidates && shadowLight->GetIsFrustumLight()) {
						const auto& descriptors = shadowLight->GetRuntimeData().shadowmapDescriptors;
						if (const auto* lightCamera = descriptors.empty() ? nullptr : descriptors[0].camera.get())
							frame.missedSpots.push_back({ candidate.light, lightCamera->world, const_cast<RE::NiCamera*>(lightCamera)->GetRuntimeData2().viewFrustum });
					}
					Features::Shadows::Native::ReleaseLight(*shadowLight);
					continue;
				}
				keepLight(candidate.light, candidate.order, candidate.seen);
			}
		}
		frame.focusCount = std::min<std::uint32_t>(Global<std::uint32_t>(Engine::Address::kFocusTargetCount), 4u);
		if (frame.sun && focusFlags[frame.sun])
			frame.focusHosts.push_back(frame.sun);
		for (const auto& selected : frame.locals)
			if (selected.light != frame.sun && focusFlags[selected.light])
				frame.focusHosts.push_back(selected.light);
		// The loop above can leave two hosts, as the engine's does: last frame's, and an earlier light that took the role because the loop
		// forgot it was held. Both would draw into the same focus slices, so the first one keeps them. The other's own map still has the
		// focus targets.
		if (frame.focusHosts.size() > 1) {
			for (const auto* light : std::span(frame.focusHosts).subspan(1))
				const_cast<RE::BSShadowLight*>(light)->GetRuntimeData().drawFocusShadows = false;
			frame.focusHosts.resize(1);
		}
		// Prune lights that are gone, because a freed light's address may be reused.
		if (focusFlags.size() > 64) {
			std::unordered_map<const RE::BSShadowLight*, bool> live;
			for (const auto& pointer : runtime.activeShadowLights)
				if (const auto it = focusFlags.find(pointer.get()); it != focusFlags.end())
					live.insert(*it);
			if (frame.sun)
				live.insert_or_assign(frame.sun, focusFlags[frame.sun]);
			focusFlags = std::move(live);
		}
		if (lightRooms.size() > 64) {
			std::unordered_map<const RE::BSShadowLight*, PortalViews::LightRooms> live;
			for (const auto& pointer : runtime.activeShadowLights)
				if (const auto it = lightRooms.find(pointer.get()); it != lightRooms.end())
					live.insert(std::move(*it));
			lightRooms = std::move(live);
		}
		// A light kept again takes this walk's context.
		for (const auto& selected : frame.locals) {
			auto it = std::find_if(frame.frameLights.begin(), frame.frameLights.end(), [&](const auto& a_entry) { return a_entry.light == selected.light; });
			if (it == frame.frameLights.end())
				it = frame.frameLights.insert(frame.frameLights.end(), FrameLight{ selected.light });
			it->portalContext = selected.portalContext;
			it->portalWalk = selected.portalWalk;
		}
		std::vector<Portals::ContextHold> contexts;
		if (auto cameraContext = PortalViews::Get().MainContext(); cameraContext && cameraContext->frame == frame.sceneFrame)
			contexts.push_back(std::move(cameraContext));
		for (auto& entry : frame.frameLights) {
			entry.portalContextIndex = ~0u;
			if (entry.portalContext) {
				entry.portalContextIndex = static_cast<std::uint32_t>(contexts.size());
				contexts.push_back(entry.portalContext);
			}
		}
		for (auto& selected : frame.locals)
			if (const auto* entry = frame.LightOf(selected.light))
				selected.portalContextIndex = entry->portalContextIndex;
		// Changes on every selection, even twice in one frame. Zero is never used.
		static std::uint64_t publication = 0;
		if (++publication == 0)
			++publication;
		// This runs inside the engine's detour, so a failed encode publishes nothing instead of throwing.
		try {
			frame.portalContexts = Portals::EncodeContexts(contexts, publication);
		} catch (const std::exception& e) {
			frame.portalContexts.clear();
			for (auto& selected : frame.locals)
				selected.portalContextIndex = ~0u;
			for (auto& entry : frame.frameLights)
				entry.portalContextIndex = ~0u;
			logger::error("[DCLF][structural-gap] point-light context atlas not encoded at frame {}: {}", frame.sceneFrame, e.what());
		}
		frame.valid = true;
		// The board holds spans into frame, valid until the next Select.
		ShadowViews::LightSlots().Publish(frame.sceneFrame, frame.slots, frame.focusHosts, frame.focusCount);
		TellKeptLights(frame);
		ProbeLightRooms(a_native);
		if (history) {
			std::ranges::stable_sort(noted, {}, &Candidate::order);
			NoteHistory(noted);
		}
	}

	void LightSelection::TellKeptLights(const Frame& a_frame)
	{
		const auto& spot = Extensions::ShadowSourceOf(Api::ShadowSource::Spot);
		const auto& point = Extensions::ShadowSourceOf(Api::ShadowSource::Point);
		for (const auto& selected : a_frame.locals) {
			auto* light = const_cast<RE::BSShadowLight*>(selected.light);
			const auto* source = light->GetIsFrustumLight() ? &spot : light->GetIsParabolicLight() ? &point :
			                                                                                         nullptr;
			if (source && source->lightKept)
				source->lightKept({ selected.light, a_frame.sceneFrame });
		}
	}

	struct LightSelection::Hooks
	{
		struct CalculateActive
		{
			static void thunk()
			{
				auto& selection = LightSelection::Get();
				func();
				selection.Select();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	};

	void LightSelection::Install()
	{
		if (installed)
			return;
		if (!kCalculateActive.Known()) {
			logger::warn("[DCLF] light selection: CalculateActiveShadowCasterLights is not known for this runtime; the engine selects the lights");
			return;
		}
		stl::detour_thunk<Hooks::CalculateActive>(REL::Offset(kCalculateActive.Get()).address());
		HookSites::NoteDetour("the light selection's CalculateActiveShadowCasterLights detour", Hooks::CalculateActive::func.address());
		installed = true;
		logger::info("[DCLF] light selection: CalculateActiveShadowCasterLights detoured (T3b)");
	}
}
