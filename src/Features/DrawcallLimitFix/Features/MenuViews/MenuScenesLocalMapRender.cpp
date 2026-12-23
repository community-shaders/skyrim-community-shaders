// The local map's render (LocalMapRenderer::Render, SE 16094, AE 16335) by CS, in two halves. The first copies what the draws read of
// the scene into a LocalMapRequest, the second makes the draws of the copy. The map menu runs both at once inside the UI stage. A
// plugin's map is copied on the game thread and drawn by the render thread, which gets the copy with a frame ticket.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"

#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace DCLF::Features::MenuViews::Scenes::Native
{
	namespace
	{
		using MapMemory = ::RenderGraph::Frame::MemoryDemand::Use;
		using MapClock = std::chrono::steady_clock;

		std::uint64_t MicrosecondsSince(MapClock::time_point a_start)
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(MapClock::now() - a_start).count());
		}

		/**
		 * @brief One local map, copied from the scene. It is not changed once made, and it holds every buffer and texture it names, so its
		 * draws read no engine object and can be made in any later frame.
		 */
		struct LocalMapRequest
		{
			enum class Batch : std::uint8_t
			{
				Object,  // objects[at]
				Land,    // lands[at]
				Water,   // waters[at]
				Fog,     // objects[at], in the fog of war's own run
			};
			struct Entry
			{
				Batch batch = Batch::Object;
				std::uint32_t at = 0;
			};
			struct Object
			{
				UtilityResult result;
				ShapeFacts shape;
				std::uint32_t name = 0;  // where names holds it
			};
			struct Land
			{
				LightingFacts facts;
				ShapeFacts shape;
				std::uint32_t name = 0;
			};
			struct WaterShape
			{
				WaterFacts facts;
				ShapeFacts shape;
				std::uint32_t name = 0;
			};
			/** @brief A geometry the copy could not take. The drawing half logs it. */
			struct Refusal
			{
				Batch batch = Batch::Object;
				std::uint32_t name = 0;
				const char* why = nullptr;
				std::string detail;
			};

			std::uint64_t id = 0;  // rising, from 1. 0 for the map menu's, which is drawn at once
			Inputs in;             // without its scene node
			ShadowCameras::Camera camera;
			std::array<float, 2> texel{};  // 1 / the local map's size
			bool water = false;
			bool fogOfWar = false;
			std::vector<Entry> order;  // the draw order
			std::vector<Object> objects;
			std::vector<Land> lands;
			std::vector<WaterShape> waters;
			std::vector<Refusal> refusals;
			std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> views;  // holds the views the facts name
			std::string names{ "?", 2 };                                  // each ends with a zero
			std::size_t visible = 0;
			std::uint64_t copyUs = 0;

			const char* NameAt(std::uint32_t a_at) const { return names.c_str() + a_at; }

			std::uint32_t AddName(const RE::BSGeometry& a_geometry)
			{
				const char* name = a_geometry.name.c_str();
				if (!name || !*name)
					return 0;
				const auto at = static_cast<std::uint32_t>(names.size());
				names.append(name).push_back('\0');
				return at;
			}

			void Hold(ID3D11ShaderResourceView* a_view)
			{
				if (a_view)
					views.emplace_back().copy_from(a_view);
			}
		};
		using MapBatch = LocalMapRequest::Batch;

		const char* MapBatchName(MapBatch a_batch)
		{
			return a_batch == MapBatch::Fog ? "fog of war" : a_batch == MapBatch::Water ? "water" : "land and objects";
		}

		/** @brief The Utility view of a batch: its render mode, the camera's eye. The drawing half adds the viewport and the rows (ViewFor). */
		UtilityView MapView(View a_view, const Inputs& a_in)
		{
			UtilityView view;
			view.view = a_view;
			view.renderMode = a_view == View::LocalMapFog ? 0x13u : 0x12u;
			view.eye = a_in.eye;
			view.textureTransformBuffer = a_in.material.vanilla.textureTransformBuffer;
			return view;
		}

		/** @brief Copies a_geometry's Utility pass in a_view, if it has one. */
		void CopyObject(const UtilityView& a_view, const RE::BSGeometry& a_geometry, LocalMapRequest& a_out)
		{
			const auto batch = a_view.view == View::LocalMapFog ? MapBatch::Fog : MapBatch::Object;
			LocalMapRequest::Object object;
			std::string detail;
			if (!ComputeUtility(a_view, a_geometry, object.result, detail)) {
				if (!detail.empty())
					a_out.refusals.push_back({ batch, a_out.AddName(a_geometry), "its Utility constants could not be computed", std::move(detail) });
				return;
			}
			object.shape = ShapeFactsOf(a_geometry);
			object.name = a_out.AddName(a_geometry);
			a_out.Hold(object.result.texture);
			a_out.order.push_back({ batch, static_cast<std::uint32_t>(a_out.objects.size()) });
			a_out.objects.push_back(std::move(object));
		}

		void CopyLand(const RE::BSGeometry& a_geometry, LocalMapRequest& a_out)
		{
			LocalMapRequest::Land land;
			auto& facts = land.facts;
			std::string detail;
			if (!LightingFactsOf(a_out.in, a_geometry, facts, detail)) {
				a_out.refusals.push_back({ MapBatch::Land, a_out.AddName(a_geometry), "its Lighting constants could not be computed", std::move(detail) });
				return;
			}
			// The land's only light is the sun, which the inputs hold by value.
			facts.lights = {};
			facts.state = LandStateOf(a_geometry);
			land.shape = ShapeFactsOf(a_geometry);
			land.name = a_out.AddName(a_geometry);
			for (std::uint32_t i = 0; i < facts.material.textureCount; ++i)
				a_out.Hold(facts.material.textures[i].view);
			a_out.Hold(facts.heightMap);
			a_out.order.push_back({ MapBatch::Land, static_cast<std::uint32_t>(a_out.lands.size()) });
			a_out.lands.push_back(std::move(land));
		}

		void CopyWater(const RE::BSGeometry& a_geometry, LocalMapRequest& a_out)
		{
			LocalMapRequest::WaterShape water;
			std::string detail;
			if (!WaterFactsOf(a_geometry, water.facts, detail)) {
				a_out.refusals.push_back({ MapBatch::Water, a_out.AddName(a_geometry), "its water constants could not be computed", std::move(detail) });
				return;
			}
			water.shape = ShapeFactsOf(a_geometry);
			water.name = a_out.AddName(a_geometry);
			a_out.Hold(water.facts.normals);
			a_out.waters.push_back(std::move(water));
		}

		/**
		 * @brief The first half: everything the local map's draws read of the engine. Null without a camera. A capture point: the game
		 * thread, or the UI stage's DrawInterface, during which the game thread does not run.
		 */
		std::shared_ptr<LocalMapRequest> CopyLocalMap(const void* a_renderer)
		{
			ZoneScopedN("CS.LocalMap.Copy");
			const auto start = MapClock::now();
			CS_ENGINE_READ_MARK(Scene, CapturePoint);
			const auto scene = CollectLocalMap(a_renderer);
			if (!scene.camera)
				return nullptr;
			const auto& camera = *scene.camera;
			auto out = std::make_shared<LocalMapRequest>();
			const LocalMapTreeDetail trees;
			out->in = SampleLocalMapInputs(camera);
			out->in.sceneNode = nullptr;
			out->Hold(out->in.technique.shadowMask);
			ShadowCameras::CameraMatrices(camera, out->camera);
			static const REL::Relocation<const std::uint32_t*> width{ RELOCATION_ID(524976, 411457) }, height{ RELOCATION_ID(524977, 411458) };
			out->texel = { 1.0f / static_cast<float>(*width.get()), 1.0f / static_cast<float>(*height.get()) };
			out->water = scene.water;

			// The land and objects batch, then its water (the post-resolve group after them, FinishAccumulatingPostResolveDepth).
			thread_local std::vector<RE::BSGeometry*> visible;
			LocalMapVisible(scene.roots, camera, visible);
			out->visible = visible.size();
			out->order.reserve(visible.size());
			out->objects.reserve(visible.size());
			const auto mapView = MapView(View::LocalMap, out->in);
			for (const auto* geometry : visible) {
				switch (LocalMapPassOf(*geometry, View::LocalMap, scene.water)) {
				case LocalMapPass::Utility:
					CopyObject(mapView, *geometry, *out);
					break;
				case LocalMapPass::Land:
					CopyLand(*geometry, *out);
					break;
				case LocalMapPass::Water:
					CopyWater(*geometry, *out);
					break;
				case LocalMapPass::Tree:
					out->refusals.push_back({ MapBatch::Object, out->AddName(*geometry), "tree LOD (BSDistantTreeShader), which the local map's port does not draw", {} });
					break;
				default:
					break;
				}
			}
			for (std::uint32_t i = 0; i < out->waters.size(); ++i)
				out->order.push_back({ MapBatch::Water, i });

			// The fog of war batch: its root's Utility passes in render mode 0x13, alpha only.
			if (scene.fogOfWar && scene.fogRoot) {
				out->fogOfWar = true;
				const auto fogView = MapView(View::LocalMapFog, out->in);
				const LocalMapRoot fogRoot{ scene.fogRoot, false };
				LocalMapVisible(std::span(&fogRoot, 1), camera, visible);
				for (const auto* geometry : visible)
					if (LocalMapPassOf(*geometry, View::LocalMapFog, scene.water) == LocalMapPass::Utility)
						CopyObject(fogView, *geometry, *out);
			}
			visible.clear();
			out->copyUs = MicrosecondsSince(start);
			return out;
		}

		/** @brief Makes a request's draws. It reads the request and CS's own state only. Render owner, inside a family batch. */
		class LocalMapDraws
		{
		public:
			explicit LocalMapDraws(const LocalMapRequest& a_request) :
				request(a_request), water(SampleLocalMapWater(a_request.in, a_request.water)), mapView(ViewFor(View::LocalMap)), fogView(ViewFor(View::LocalMapFog)) {}

			/** @brief Appends a_entry's draw to a_run, whose land rows are at a_frame. Null when added, else why not. */
			const char* Add(const LocalMapRequest::Entry& a_entry, Run& a_run, std::uint32_t& a_frame, std::string& a_detail) const
			{
				switch (a_entry.batch) {
				case MapBatch::Land: {
					const auto& land = request.lands[a_entry.at];
					return AddLand(request.in, land.facts, land.shape, a_run, a_frame, a_detail);
				}
				case MapBatch::Water: {
					const auto& shape = request.waters[a_entry.at];
					return AddWater(water, shape.facts, shape.shape, mapView, a_run, a_detail);
				}
				default: {
					const auto& object = request.objects[a_entry.at];
					return AddUtility(a_entry.batch == MapBatch::Fog ? fogView : mapView, object.result, object.shape, a_run, a_detail);
				}
				}
			}

			const char* NameAt(const LocalMapRequest::Entry& a_entry) const
			{
				return request.NameAt(a_entry.batch == MapBatch::Land ? request.lands[a_entry.at].name :
				                      a_entry.batch == MapBatch::Water ? request.waters[a_entry.at].name :
				                                                      request.objects[a_entry.at].name);
			}

		private:
			UtilityView ViewFor(View a_view) const
			{
				auto view = MapView(a_view, request.in);
				view.viewport = MenuViewport(kLocalMapSwapTarget, DrawState{});
				UtilityFrameRows(request.camera, view.frame);
				return view;
			}

			const LocalMapRequest& request;
			Water::Port::FrameInputs water;
			UtilityView mapView, fogView;
		};

		std::shared_ptr<Run> MapRun(View a_view)
		{
			auto run = std::make_shared<Run>();
			run->view = a_view;
			return run;
		}

		struct MapDrawingState
		{
			std::uint64_t renders = 0, leftOut = 0;
			// A plugin's map. The render thread keeps the newest one until it can draw all of it.
			std::uint64_t newest = 0;                       // the newest request taken from a ticket
			std::shared_ptr<const LocalMapRequest> waiting;
			std::uint32_t blockedBy = ~0u;                  // the entry it waits for, ~0u for none
		};
		/** @brief The render owner's. */
		MapDrawingState& MapDrawing()
		{
			static MapDrawingState state;
			return state;
		}

		/**
		 * @brief The second half: a_request's draws and ISLocalMap. With a_whole the map is drawn whole or not at all: false while a draw
		 * waits for its shader or a texture (Waits), whose entry a_blockedBy then names. Else such a draw is left out, and the map
		 * menu's next render has it. The memory is held and the clients can take the runs. Render owner, inside the UI stage.
		 */
		bool DrawLocalMap(const LocalMapRequest& a_request, bool a_whole, std::uint32_t* a_blockedBy)
		{
			ZoneScopedN("CS.LocalMap.Draw");
			auto& state = MapDrawing();
			QueueLocalMapPrograms();
			// The frame's family resources start before the draws lease theirs.
			Family::BeginBatch();
			const LocalMapDraws draws(a_request);
			const auto map = MapRun(View::LocalMap), fog = MapRun(View::LocalMapFog);
			std::uint32_t mapFrame = ~0u, fogFrame = ~0u;
			for (std::uint32_t i = 0; i < a_request.order.size(); ++i) {
				const auto& entry = a_request.order[i];
				const bool ofFog = entry.batch == MapBatch::Fog;
				std::string detail;
				const char* why = draws.Add(entry, ofFog ? *fog : *map, ofFog ? fogFrame : mapFrame, detail);
				if (!why)
					continue;
				if (a_whole && Waits(why, detail)) {
					*a_blockedBy = i;
					return false;
				}
				Refuse("local map", MapBatchName(entry.batch), draws.NameAt(entry), why, detail, state.leftOut);
			}
			for (const auto& refusal : a_request.refusals)
				Refuse("local map", MapBatchName(refusal.batch), a_request.NameAt(refusal.name), refusal.why, refusal.detail, state.leftOut);

			// The render clears kLOCAL_MAP_SWAP to (0, 0, 0, 1): only the fog of war writes alpha. The land and objects' pass clears its depth.
			constexpr float kClear[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
			if (!::RenderGraph::Engine::Skeleton::ClearColour(RE::RENDER_TARGET::kLOCAL_MAP_SWAP, kClear))
				::RenderGraph::Fatal("local map", "kLOCAL_MAP_SWAP's clear was not taken");
			const auto mapDraws = map->draws.size(), fogDraws = fog->draws.size();
			SceneDraws::Hand(map);
			if (a_request.fogOfWar)
				SceneDraws::Hand(fog);
			// ISLocalMap from kLOCAL_MAP_SWAP into kLOCAL_MAP, its row 1 / the local map's size.
			if (!::RenderGraph::Engine::ImageSpace::LocalMapEffect(a_request.texel[0], a_request.texel[1]))
				::RenderGraph::Fatal("local map", "ISLocalMap could not be staged");
			if (state.renders++ == 0)
				logger::info("[DCLF] local map: the first native render: {} visible, {} land and object draws, {} fog of war draws", a_request.visible, mapDraws, fogDraws);
			return true;
		}

		/** @brief Whether the local map's targets have their memory and its clients take a run. Asks for the memory. Render owner. */
		bool CanDrawLocalMap()
		{
			::RenderGraph::Frame::MemoryDemand::Want(MapMemory::LocalMap);
			return ::RenderGraph::Frame::MemoryDemand::Held(MapMemory::LocalMap) && SceneDraws::CanTake(View::LocalMap);
		}

		/** @brief The newest request no ticket has taken yet. The game thread's. */
		std::shared_ptr<const LocalMapRequest>& AskedMap()
		{
			static std::shared_ptr<const LocalMapRequest> asked;
			return asked;
		}

		struct MapCostCounters
		{
			std::atomic<std::uint64_t> asked{ 0 }, drawn{ 0 }, gameUs{ 0 }, renderUs{ 0 };
		};
		MapCostCounters& MapCosts()
		{
			static MapCostCounters counters;
			return counters;
		}

		std::shared_ptr<const void> TakeMapRequest()
		{
			return std::exchange(AskedMap(), nullptr);
		}

		/** @brief A ticket no render drew: its map, unless a newer one was asked for. */
		std::shared_ptr<const void> FoldMapRequests(const std::shared_ptr<const void>& a_older, const std::shared_ptr<const void>& a_fresh)
		{
			return a_fresh ? a_fresh : a_older;
		}

		/**
		 * @brief Draws a plugin's map at the start of the UI stage, before the displays that may show it. Each request is drawn once, so a
		 * ticket rendered again draws none. It waits here while the targets have no memory, a shader compiles or a texture streams in, and
		 * while the map menu draws its own map into the same targets. The frame waits for none of these.
		 */
		void DrawRequestedMap(bool a_mapMenu)
		{
			auto& state = MapDrawing();
			if (const auto part = std::static_pointer_cast<const LocalMapRequest>(TicketPartHeld(TicketPart::LocalMap)); part && part->id > state.newest) {
				state.newest = part->id;
				state.waiting = part;
				state.blockedBy = ~0u;
			}
			if (!state.waiting || a_mapMenu || !CanDrawLocalMap())
				return;
			ZoneScopedN("CS.LocalMap.Requested");
			const auto start = MapClock::now();
			const auto request = state.waiting;
			// The entry the last try stopped at, alone: until it can be drawn, the rest need not be tried.
			if (state.blockedBy != ~0u) {
				Family::BeginBatch();
				const auto& entry = request->order[state.blockedBy];
				Run probe{ .view = entry.batch == MapBatch::Fog ? View::LocalMapFog : View::LocalMap };
				std::uint32_t frame = ~0u;
				std::string detail;
				const char* why = LocalMapDraws(*request).Add(entry, probe, frame, detail);
				if (why && Waits(why, detail))
					return;
				state.blockedBy = ~0u;
			}
			if (!DrawLocalMap(*request, true, &state.blockedBy))
				return;
			state.waiting = nullptr;
			const auto renderUs = MicrosecondsSince(start);
			auto& costs = MapCosts();
			const auto gameUs = costs.gameUs.fetch_add(request->copyUs, std::memory_order_relaxed) + request->copyUs;
			const auto allRenderUs = costs.renderUs.fetch_add(renderUs, std::memory_order_relaxed) + renderUs;
			const auto drawn = costs.drawn.fetch_add(1, std::memory_order_relaxed) + 1;
			// The first ones, then each doubling.
			if (drawn <= 4 || std::has_single_bit(drawn))
				logger::info("[DCLF] local map: a plugin's map {} drawn ({} of {} asked for): {} visible, {} draws copied, game thread {} us, render thread {} us; average {} us and {} us",
					request->id, drawn, costs.asked.load(std::memory_order_relaxed), request->visible, request->order.size(), request->copyUs, renderUs, gameUs / drawn, allRenderUs / drawn);
		}
	}

	void RenderLocalMap(const void* a_renderer)
	{
		if (!CanDrawLocalMap())
			return;
		if (const auto request = CopyLocalMap(a_renderer))
			DrawLocalMap(*request, false, nullptr);
	}

	void RequestLocalMap(const void* a_renderer)
	{
		// Asked for now, so the memory can be there when the request arrives.
		::RenderGraph::Frame::MemoryDemand::Want(MapMemory::LocalMap);
		const auto globals = FrameGlobals::OfUpdate();
		if (!globals)
			return;
		const FrameGlobals::Scope scope(globals);
		auto request = CopyLocalMap(a_renderer);
		if (!request)
			return;
		static std::uint64_t s_id = 0;
		request->id = ++s_id;
		MapCosts().asked.fetch_add(1, std::memory_order_relaxed);
		AskedMap() = std::move(request);
	}

	void RegisterLocalMapRequests()
	{
		RegisterTicketPart(TicketPart::LocalMap, &TakeMapRequest, &FoldMapRequests);
		::RenderGraph::Engine::Scaleform::SetOffscreenDraw(&DrawRequestedMap);
	}

	LocalMapCosts PluginLocalMapCosts()
	{
		const auto& costs = MapCosts();
		return { costs.asked.load(std::memory_order_relaxed), costs.drawn.load(std::memory_order_relaxed), costs.gameUs.load(std::memory_order_relaxed),
			costs.renderUs.load(std::memory_order_relaxed) };
	}

	namespace
	{
		[[maybe_unused]] const bool g_localMapAskedHolder = Snapshot::Holders::Register({ .name = "DCLF.LocalMap.Asked", .bound = Snapshot::Holders::Bound::World,
			.side = Snapshot::Holders::Side::Game, .count = [] { return Snapshot::Holders::Count{ .items = AskedMap() ? 1u : 0u }; },
			.holds = "the buffers and textures of a plugin's local map no frame ticket has taken", .end = [] { AskedMap() = nullptr; } });
		[[maybe_unused]] const bool g_localMapWaitingHolder = Snapshot::Holders::Register({ .name = "DCLF.LocalMap.Waiting", .bound = Snapshot::Holders::Bound::World,
			.side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = MapDrawing().waiting ? 1u : 0u }; },
			.holds = "the buffers and textures of a plugin's local map that waits to be drawn", .end = [] { MapDrawing().waiting = nullptr; },
			.endSide = Snapshot::Holders::Side::Render });
	}
}
