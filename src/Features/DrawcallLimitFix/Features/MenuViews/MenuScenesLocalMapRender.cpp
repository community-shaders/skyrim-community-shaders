// The local map's render (LocalMapRenderer::Render, SE 16094, AE 16335) by CS, in two halves. The first copies what the draws read of
// the scene into a LocalMapRequest, the second makes the draws of the copy. The map menu runs both at once inside the UI stage. A
// plugin's map is copied on the game thread and drawn by the render thread, which gets the copy with a frame ticket.

#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/ShadowCameras.h"

#include "Compat/LocalMapLook.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/MemoryDemand.h"

#include <array>
#include <atomic>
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
			/** @brief One draw: its facts are in its batch's list. */
			struct Entry
			{
				Batch batch = Batch::Object;
				std::uint32_t at = 0;
				std::uint32_t name = 0;  // where names holds it
				ShapeFacts shape;
			};
			/** @brief A geometry the copy could not take. The drawing half logs it. */
			struct Refusal
			{
				Batch batch = Batch::Object;
				std::uint32_t name = 0;
				NotDrawn why = nullptr;
				std::string detail;
			};

			std::uint64_t id = 0;  // rising, from 1. 0 for the map menu's, which is drawn at once
			Inputs in;             // without its scene node
			ShadowCameras::Camera camera;
			::RenderGraph::Engine::ImageSpace::LocalMapForm form;  // ISLocalMap's
			bool water = false;
			bool fogOfWar = false;
			std::vector<Entry> order;  // the draw order
			std::vector<UtilityResult> objects;
			std::vector<LightingFacts> lands;
			std::vector<WaterFacts> waters;
			std::vector<Refusal> refusals;
			std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> views;  // holds the views the facts name
			std::string names{ "?", 2 };                                  // each ends with a zero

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

			/** @brief Appends a_geometry's draw, whose facts go to the end of a_list, a_batch's. */
			template <class Facts>
			void Add(Batch a_batch, const RE::BSGeometry& a_geometry, std::vector<Facts>& a_list, Facts&& a_facts)
			{
				order.push_back({ a_batch, static_cast<std::uint32_t>(a_list.size()), AddName(a_geometry), ShapeFactsOf(a_geometry) });
				a_list.push_back(std::move(a_facts));
			}

			void Refuse(Batch a_batch, const RE::BSGeometry& a_geometry, NotDrawn a_why, std::string a_detail)
			{
				refusals.push_back({ a_batch, AddName(a_geometry), a_why, std::move(a_detail) });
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
			return a_batch == MapBatch::Fog ? "fog of war" : a_batch == MapBatch::Water ? "water" :
			                                                                              "land and objects";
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
			UtilityResult object;
			std::string detail;
			if (!ComputeUtility(a_view, a_geometry, object, detail)) {
				if (!detail.empty())
					a_out.Refuse(batch, a_geometry, "its Utility constants could not be computed", std::move(detail));
				return;
			}
			a_out.Hold(object.texture);
			a_out.Add(batch, a_geometry, a_out.objects, std::move(object));
		}

		void CopyLand(const RE::BSGeometry& a_geometry, LocalMapRequest& a_out)
		{
			LightingFacts facts;
			std::string detail;
			if (!LightingFactsOf(a_out.in, a_geometry, facts, detail))
				return a_out.Refuse(MapBatch::Land, a_geometry, "its Lighting constants could not be computed", std::move(detail));
			// The land's only light is the sun, which the inputs hold by value.
			facts.lights = {};
			facts.state = LandStateOf(a_geometry);
			for (std::uint32_t i = 0; i < facts.material.textureCount; ++i)
				a_out.Hold(facts.material.textures[i].view);
			if (facts.projected)
				for (auto* view : facts.projected->textures.views)
					a_out.Hold(view);
			a_out.Add(MapBatch::Land, a_geometry, a_out.lands, std::move(facts));
		}

		void CopyWater(const RE::BSGeometry& a_geometry, LocalMapRequest& a_out)
		{
			WaterFacts facts;
			std::string detail;
			if (!WaterFactsOf(a_geometry, facts, detail))
				return a_out.Refuse(MapBatch::Water, a_geometry, "its water constants could not be computed", std::move(detail));
			a_out.Hold(facts.normals);
			a_out.Add(MapBatch::Water, a_geometry, a_out.waters, std::move(facts));
		}

		/**
		 * @brief The first half: everything the local map's draws read of the engine. Null without a camera. A capture point: the game
		 * thread, or the UI stage's DrawInterface, during which the game thread does not run.
		 */
		std::shared_ptr<LocalMapRequest> CopyLocalMap(const void* a_renderer, const Compat::LocalMapLook& a_look)
		{
			ZoneScopedN("CS.LocalMap.Copy");
			CS_ENGINE_READ_MARK(Scene);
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
			out->form.texel = { 1.0f / static_cast<float>(*width.get()), 1.0f / static_cast<float>(*height.get()) };
			out->form.fogOfWar = scene.fogOfWar;
			out->form.look = a_look;
			out->water = scene.water;

			// The land and objects batch, then its water (the post-resolve group after them, FinishAccumulatingPostResolveDepth).
			thread_local std::vector<RE::BSGeometry*> visible;
			LocalMapVisible(scene.roots, camera, visible);
			out->order.reserve(visible.size());
			out->objects.reserve(visible.size());
			const auto mapView = MapView(View::LocalMap, out->in);
			std::vector<const RE::BSGeometry*> waters;
			for (const auto* geometry : visible) {
				switch (LocalMapPassOf(*geometry, View::LocalMap, scene.water)) {
				case LocalMapPass::Utility:
					CopyObject(mapView, *geometry, *out);
					break;
				case LocalMapPass::Land:
					CopyLand(*geometry, *out);
					break;
				case LocalMapPass::Water:
					waters.push_back(geometry);
					break;
				case LocalMapPass::Tree:
					out->Refuse(MapBatch::Object, *geometry, "tree LOD (BSDistantTreeShader), which the local map's port does not draw", {});
					break;
				default:
					break;
				}
			}
			for (const auto* geometry : waters)
				CopyWater(*geometry, *out);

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
			return out;
		}

		/** @brief Makes a request's draws. It reads the request and CS's own state only. Render owner, inside a family batch. */
		class LocalMapDraws
		{
		public:
			explicit LocalMapDraws(const LocalMapRequest& a_request) :
				request(a_request), water(SampleLocalMapWater(a_request.in, a_request.water)), mapView(ViewFor(View::LocalMap)), fogView(ViewFor(View::LocalMapFog)) {}

			/** @brief Appends a_entry's draw to a_run. Null when added, else why not. */
			NotDrawn Add(const LocalMapRequest::Entry& a_entry, Run& a_run, std::string& a_detail) const
			{
				switch (a_entry.batch) {
				case MapBatch::Land:
					return AddLand(request.in, request.lands[a_entry.at], a_entry.shape, a_run, a_detail);
				case MapBatch::Water:
					return AddWater(water, request.waters[a_entry.at], a_entry.shape, mapView, a_run, a_detail);
				default:
					return AddUtility(a_entry.batch == MapBatch::Fog ? fogView : mapView, request.objects[a_entry.at], a_entry.shape, a_run, a_detail);
				}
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

		/** @brief An empty run of a_batch's view. */
		Run MapRun(MapBatch a_batch)
		{
			return { .view = a_batch == MapBatch::Fog ? View::LocalMapFog : View::LocalMap, .targets = { kLocalMapSwapTarget, -1, -1 } };
		}

		struct MapDrawingState
		{
			// A plugin's map. The render thread keeps the newest one until it can draw all of it.
			std::uint64_t newest = 0;  // the newest request taken from a ticket
			std::shared_ptr<const LocalMapRequest> waiting;
			// Newer maps come in before one can be drawn whole. Then the newest is drawn without what still waits, so a plugin that asks in
			// every update has its map while textures stream in.
			bool repeated = false;
			std::uint32_t blockedBy = ~0u;  // the entry it waits for, ~0u for none
		};
		/** @brief The render owner's. */
		MapDrawingState& MapDrawing()
		{
			static MapDrawingState state;
			return state;
		}

		/**
		 * @brief The second half: a_request's draws and ISLocalMap. With a_whole the map is drawn whole or not at all: false while a draw
		 * waits for its shader or a texture (Waits). Else such a draw is left out, and the next render has it. a_blockedBy, which may be
		 * null, gets the entry of such a draw. The memory is held and the clients can take the runs. Render owner, inside the UI stage.
		 */
		bool DrawLocalMap(const LocalMapRequest& a_request, bool a_whole, std::uint32_t* a_blockedBy)
		{
			ZoneScopedN("CS.LocalMap.Draw");
			QueueLocalMapPrograms();
			const LocalMapDraws draws(a_request);
			const auto map = std::make_shared<Run>(MapRun(MapBatch::Object)), fog = std::make_shared<Run>(MapRun(MapBatch::Fog));
			for (std::uint32_t i = 0; i < a_request.order.size(); ++i) {
				const auto& entry = a_request.order[i];
				std::string detail;
				const NotDrawn why = draws.Add(entry, entry.batch == MapBatch::Fog ? *fog : *map, detail);
				if (!why)
					continue;
				if (a_blockedBy && why.Waits()) {
					*a_blockedBy = i;
					if (a_whole)
						return false;
				}
				Refuse("local map", MapBatchName(entry.batch), a_request.NameAt(entry.name), why, detail);
			}
			for (const auto& refusal : a_request.refusals)
				Refuse("local map", MapBatchName(refusal.batch), a_request.NameAt(refusal.name), refusal.why, refusal.detail);

			// The render clears kLOCAL_MAP_SWAP to (0, 0, 0, 1): only the fog of war writes alpha. The land and objects' pass clears its depth.
			constexpr float kClear[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
			::RenderGraph::Engine::Skeleton::ClearColour(RE::RENDER_TARGET::kLOCAL_MAP_SWAP, kClear);
			SceneDraws::Hand(map);
			if (a_request.fogOfWar)
				SceneDraws::Hand(fog);
			// ISLocalMap from kLOCAL_MAP_SWAP into kLOCAL_MAP, with the request's form.
			if (!::RenderGraph::Engine::ImageSpace::LocalMapEffect(a_request.form))
				::RenderGraph::Fatal("local map", "ISLocalMap could not be staged");
			return true;
		}

		/** @brief Whether the local map's targets have their memory and its clients take a run. Asks for the memory. Render owner. */
		bool CanDrawLocalMap()
		{
			::RenderGraph::Frame::MemoryDemand::Want(MapMemory::LocalMap);
			return ::RenderGraph::Frame::MemoryDemand::Held(MapMemory::LocalMap) && SceneDraws::Clients().CanTake(View::LocalMap);
		}

		/** @brief The newest request no ticket has taken yet. The game thread's. */
		std::shared_ptr<const LocalMapRequest>& AskedMap()
		{
			static std::shared_ptr<const LocalMapRequest> asked;
			return asked;
		}

		std::atomic<std::uint64_t> g_mapsAsked{ 0 }, g_mapsDrawn{ 0 };  // plugins' maps since the start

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
		 * ticket rendered again draws none. It waits here while the targets have no memory, a shader compiles or a texture streams in
		 * (unless newer maps keep coming), and while the map menu draws its own map into the same targets. The frame waits for none of
		 * these.
		 */
		void DrawRequestedMap(bool a_mapMenu)
		{
			auto& state = MapDrawing();
			if (const auto part = std::static_pointer_cast<const LocalMapRequest>(TicketPartHeld(TicketPart::LocalMap)); part && part->id > state.newest) {
				state.newest = part->id;
				state.repeated |= state.waiting != nullptr;
				state.waiting = part;
				state.blockedBy = ~0u;
			}
			if (!state.waiting || a_mapMenu || !CanDrawLocalMap())
				return;
			ZoneScopedN("CS.LocalMap.Requested");
			const auto request = state.waiting;
			// The entry the last try stopped at, alone: until it can be drawn, the rest need not be tried.
			if (state.blockedBy != ~0u && !state.repeated) {
				const auto& entry = request->order[state.blockedBy];
				Run probe = MapRun(entry.batch);
				std::string detail;
				const NotDrawn why = LocalMapDraws(*request).Add(entry, probe, detail);
				if (why.Waits())
					return;
			}
			state.blockedBy = ~0u;
			if (!DrawLocalMap(*request, !state.repeated, &state.blockedBy))
				return;
			// Once nothing waits, maps are drawn whole again.
			state.repeated = state.repeated && state.blockedBy != ~0u;
			state.waiting = nullptr;
			g_mapsDrawn.fetch_add(1, std::memory_order_relaxed);
		}
	}

	void RenderLocalMap(const void* a_renderer)
	{
		if (!CanDrawLocalMap())
			return;
		if (const auto request = CopyLocalMap(a_renderer, ::RenderGraph::Engine::ImageSpace::MapMenuLook()))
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
		auto request = CopyLocalMap(a_renderer, ::RenderGraph::Engine::ImageSpace::ReadLocalMapLook());
		if (!request)
			return;
		static std::uint64_t s_id = 0;
		request->id = ++s_id;
		g_mapsAsked.fetch_add(1, std::memory_order_relaxed);
		AskedMap() = std::move(request);
	}

	void RegisterLocalMapRequests()
	{
		RegisterTicketPart(TicketPart::LocalMap, &TakeMapRequest, &FoldMapRequests);
		::RenderGraph::Engine::Scaleform::SetOffscreenDraw(&DrawRequestedMap);
	}

	LocalMapCounts PluginLocalMapCounts()
	{
		return { g_mapsAsked.load(std::memory_order_relaxed), g_mapsDrawn.load(std::memory_order_relaxed) };
	}

	namespace
	{
		[[maybe_unused]] const bool g_localMapAskedHolder = Snapshot::Holders::Register({ .name = "DCLF.LocalMap.Asked", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game, .count = [] { return Snapshot::Holders::Count{ .items = AskedMap() ? 1u : 0u }; }, .holds = "the buffers and textures of a plugin's local map no frame ticket has taken", .end = [] { AskedMap() = nullptr; } });
		[[maybe_unused]] const bool g_localMapWaitingHolder = Snapshot::Holders::Register({ .name = "DCLF.LocalMap.Waiting", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = MapDrawing().waiting ? 1u : 0u }; }, .holds = "the buffers and textures of a plugin's local map that waits to be drawn", .end = [] { MapDrawing().waiting = nullptr; }, .endSide = Snapshot::Holders::Side::Render });
	}
}
