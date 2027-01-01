#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Shading/GeometryPort.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"
#include "Utils/Zones.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/Capture/MapScene.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/Pipelines/EngineStates.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/MembershipPass.h"
#include "Utils/Game.h"

#include <ankerl/unordered_dense.h>

namespace SceneRenderer
{
	namespace
	{
		using Engine::Global;

		constexpr std::size_t kAccumulatorDeferredShadow = 0x178;
		constexpr Engine::Offset kLodRadiusBase{ { 390882 }, { 513158 } };
		constexpr Engine::Offset kLodExponentScale{ { 390887 }, { 513163 } };
		constexpr Engine::Offset kLodPowBase{ { 390883 }, { 513159 } };

		// Looked up once, since GetINISetting walks the collection by name, and read every frame.
		struct CachedSetting
		{
			const char* name;
			float fallback;
			RE::Setting* setting = nullptr;
			bool looked = false;
			float Get()
			{
				if (!std::exchange(looked, true))
					setting = RE::GetINISetting(name);
				return setting ? setting->GetFloat() : fallback;
			}
		};
		CachedSetting iniSpecularStart{ "fSpecularLODFadeStart:LightingShader", 0.09f };
		CachedSetting iniSpecularEnd{ "fSpecularLODFadeEnd:LightingShader", 0.10f };
		CachedSetting iniEnvmapStart{ "fEnvmapLODFadeStart:LightingShader", 0.09f };
		CachedSetting iniEnvmapEnd{ "fEnvmapLODFadeEnd:LightingShader", 0.10f };
		// AE 391090 and AE 391093.
		CachedSetting iniRefractionStart{ "fRefractionLODFadeStart:LightingShader", 0.025f };
		CachedSetting iniRefractionEnd{ "fRefractionLODFadeEnd:LightingShader", 0.03f };
		CachedSetting iniDecalStart{ "fDecalLODFadeStart:LightingShader", 0.05f };
		CachedSetting iniDecalEnd{ "fDecalLODFadeEnd:LightingShader", 0.06f };

		bool Hidden(const RE::NiAVObject* a_object) { return Engine::IsHidden(a_object); }

		// The nodes are almost always last frame's in the same order, so the last sort order is tried first.
		using HiddenList = std::vector<std::pair<const RE::NiAVObject*, bool>>;
		std::vector<const RE::NiAVObject*> sortedNodes;  // the last sort's input
		std::vector<std::uint32_t> sortOrder;            // positions in it, sorted
		HiddenList sortScratch;

		void SortCullHidden(HiddenList& a_list)
		{
			const std::size_t n = a_list.size();
			sortScratch.resize(n);
			if (std::ranges::equal(a_list, sortedNodes, {}, &HiddenList::value_type::first)) {
				for (std::size_t i = 0; i < n; ++i)
					sortScratch[i] = a_list[sortOrder[i]];
				// A node listed twice is ordered by its bits.
				if (std::is_sorted(sortScratch.begin(), sortScratch.end())) {
					a_list.swap(sortScratch);
					return;
				}
			}
			sortedNodes.resize(n);
			sortOrder.resize(n);
			for (std::size_t i = 0; i < n; ++i) {
				sortedNodes[i] = a_list[i].first;
				sortOrder[i] = static_cast<std::uint32_t>(i);
			}
			std::sort(sortOrder.begin(), sortOrder.end(), [&](std::uint32_t a_a, std::uint32_t a_b) { return a_list[a_a] < a_list[a_b]; });
			for (std::size_t i = 0; i < n; ++i)
				sortScratch[i] = a_list[sortOrder[i]];
			a_list.swap(sortScratch);
		}

		/** @brief A node of the subtree, with its hidden bit now and at the engine's last culls of the view. */
		struct SubtreeNode
		{
			const RE::NiAVObject* key = nullptr;
			bool geometry = false, hidden = false, culled = false, saved = false;
		};

		/**
		 * @brief The first-person subtree's bits, kept up to date by its events. The live tree is walked only when membership changed. A detached key
		 * leaves at once, so a freed and reused address is a new node. Game thread only, so nothing locks it.
		 */
		struct Subtree
		{
			const RE::NiAVObject* root = nullptr;  // dereferenced only on the game thread inside the frame
			std::vector<SubtreeNode> nodes;        // an entry's index is stable until the next walk
			ankerl::unordered_dense::map<const RE::NiAVObject*, std::uint32_t> index;
			std::shared_ptr<const std::vector<const RE::NiAVObject*>> geometry;  // sorted, a new list for each walk
			std::vector<std::uint32_t> saved;                                    // entries whose culled bit was saved since the last culls
			bool edited = false;                                                 // an attach or detached key since the last walk
			bool culled = false;                                                 // the culls were seen for this root
			std::uint64_t changes = 0;                                           // of bits or membership
			std::uint64_t capturedChanges = ~0ull;                               // changes as capturedBits was taken
		} subtree;
		// The members as the last capture listed them, in node order. Apart from subtree, which starts over with each root.
		std::vector<std::pair<const RE::NiAVObject*, bool>> capturedBits;
		std::uint64_t rootBitsSerial = 0;  // FrameGlobals::viewRootBits, with capturedBits

		bool CulledBit(const SubtreeNode& a_node) { return subtree.culled && a_node.saved ? a_node.culled : a_node.hidden; }

		/** @brief Game thread, inside the frame. */
		void LiveSubtree(const RE::NiAVObject* a_root, std::vector<SubtreeNode>& a_out)
		{
			a_out.clear();
			if (!const_cast<RE::NiAVObject*>(a_root)->AsNode())
				return;
			Engine::ForEachLive(a_root, [&](RE::NiAVObject& a_object, std::uint32_t a_depth) {
				if (a_depth)
					a_out.push_back({ &a_object, a_object.AsGeometry() != nullptr, Hidden(&a_object) });
			});
			std::ranges::sort(a_out, {}, &SubtreeNode::key);
		}

		/** @brief Indexed keys keep their bits and new ones take the live bit. */
		void WalkSubtree()
		{
			std::vector<SubtreeNode> next;
			LiveSubtree(subtree.root, next);
			std::vector<std::uint32_t> added;  // their stores raise no event until the members are published
			for (std::uint32_t i = 0; i < next.size(); ++i) {
				auto& node = next[i];
				if (const auto it = subtree.index.find(node.key); it != subtree.index.end()) {
					const auto& kept = subtree.nodes[it->second];
					node.hidden = kept.hidden;
					node.culled = kept.culled;
					node.saved = kept.saved;
				} else
					added.push_back(i);
			}
			subtree.nodes = std::move(next);
			subtree.index.clear();
			subtree.saved.clear();
			auto geometry = std::make_shared<std::vector<const RE::NiAVObject*>>();
			for (std::uint32_t i = 0; i < subtree.nodes.size(); ++i) {
				const auto& node = subtree.nodes[i];
				subtree.index.emplace(node.key, i);
				if (node.geometry)
					geometry->push_back(node.key);
				if (node.saved)
					subtree.saved.push_back(i);
			}
			subtree.geometry = std::move(geometry);
			subtree.edited = false;
			++subtree.changes;
			// For the hidden stores, since the hooks' threads do not read their objects' parents.
			std::vector<const void*> members;
			members.reserve(subtree.nodes.size());
			for (const auto& node : subtree.nodes)
				members.push_back(node.key);
			SceneTracker::WatchSubtreeMembers(std::move(members));
			// Read a new key's bit again after publishing it. A store before that is in this read, one after it raises an event.
			for (const std::uint32_t i : added)
				subtree.nodes[i].hidden = Hidden(subtree.nodes[i].key);
		}

		/** @brief Game thread: brings the subtree under a_root up to now. A new root, or none, starts over. False on any other thread. */
		bool SyncSubtree(const RE::NiAVObject* a_root)
		{
			if (!::FrameAnchors::IsMainThread()) {
				static std::atomic<std::uint32_t> logged{ 0 };
				if (logged.fetch_add(1, std::memory_order_relaxed) < 4)
					logger::error("[DCLF] first-person subtree: synced off the game thread (thread {}); skipped", ::GetCurrentThreadId());
				return false;
			}
			auto& events = SceneTracker::SubtreeEvents();
			if (a_root != subtree.root) {
				// Watch the new root before walking it: a store after the watch raises an event, one before is in the walk.
				events.Drain([](SceneTracker::SubtreeEvent&&) {});
				SceneTracker::WatchSubtree(a_root);
				SceneTracker::WatchSubtreeMembers({});
				subtree = {};
				subtree.root = a_root;
				if (a_root)
					WalkSubtree();
				return true;
			}
			if (!a_root)
				return true;
			events.Drain([](SceneTracker::SubtreeEvent&& a_event) {
				using Kind = SceneTracker::SubtreeEvent::Kind;
				if (a_event.kind == Kind::Attached) {
					subtree.edited = true;
					return;
				}
				const auto it = subtree.index.find(a_event.node);
				if (it == subtree.index.end())
					return;  // the next walk reads its bit
				auto& node = subtree.nodes[it->second];
				if (a_event.kind == Kind::Removed) {
					node.key = nullptr;
					subtree.index.erase(it);
					subtree.edited = true;
					return;
				}
				const bool hidden = a_event.kind == Kind::Hidden;
				if (node.hidden == hidden)
					return;
				if (subtree.culled && !node.saved) {
					node.culled = node.hidden;
					node.saved = true;
					subtree.saved.push_back(it->second);
				}
				node.hidden = hidden;
				++subtree.changes;
			});
			if (subtree.edited)
				WalkSubtree();
			return true;
		}

		std::shared_ptr<const FrameGlobals> latest = std::make_shared<FrameGlobals>();
		thread_local const FrameGlobals* scoped = nullptr;
		// On the game thread (BeginGameHalf).
		thread_local std::shared_ptr<const FrameGlobals> gameHalf;
		// The newest of them, kept after its game half (OfUpdate). The game thread's.
		std::shared_ptr<const FrameGlobals> ofUpdate;
		[[maybe_unused]] const bool ofUpdateHolder = Snapshot::Holders::Register({ .name = "FrameGlobals.OfUpdate", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game, .count = [] { return Snapshot::Holders::Count{ .items = ofUpdate ? 1u : 0u }; }, .holds = "the newest update's engine globals, with their views", .end = [] { ofUpdate = nullptr; } });

	}

	void FrameGlobals::NoteFirstPersonCulled(const RE::NiAVObject* a_root)
	{
		// The bits now are the culls'. From here a bit is saved only for nodes an event changes before the next culls.
		if (!SyncSubtree(a_root))
			return;
		if (!subtree.saved.empty() || subtree.culled != (a_root != nullptr))
			++subtree.changes;
		for (const std::uint32_t i : subtree.saved)
			subtree.nodes[i].saved = false;
		subtree.saved.clear();
		subtree.culled = a_root != nullptr;
	}

	void FrameGlobals::NoteFirstPersonBit(const RE::NiAVObject& a_object, bool a_hidden)
	{
		using Event = SceneTracker::SubtreeEvent;
		// An event that waits for the next sync may already say so. A second one changes nothing.
		if (const auto it = subtree.index.find(&a_object); it != subtree.index.end() && subtree.nodes[it->second].hidden != a_hidden)
			SceneTracker::SubtreeEvents().Push(Event{ &a_object, a_hidden ? Event::Kind::Hidden : Event::Kind::Shown });
	}

	std::shared_ptr<const FrameGlobals> FrameGlobals::Capture()
	{
		DCLF_ZONE("CS.DCLF.FrameGlobals.Capture");
		const Snapshot::EngineReads::CaptureScope captureScope;
		auto g = std::make_shared<FrameGlobals>();
		g->loading = Scene::FrameView::LoadPhaseNow() == Scene::LoadPhase::Loading;
		if (const auto& building = Snapshot::Building())
			g->gameTime = building->gameTime;
		g->interior = Util::IsGameInterior();
		g->decalBias = { 0u, DecalDepthBiasMode(1), DecalDepthBiasMode(2), DecalDepthBiasMode(3) };
		g->specularStart = iniSpecularStart.Get();
		g->specularEnd = iniSpecularEnd.Get();
		g->envmapStart = iniEnvmapStart.Get();
		g->envmapEnd = iniEnvmapEnd.Get();
		g->refractionStart = iniRefractionStart.Get();
		g->refractionEnd = iniRefractionEnd.Get();
		g->decalStart = iniDecalStart.Get();
		g->decalEnd = iniDecalEnd.Get();
		if (const auto* accumulator = Global<std::uint8_t*>(Engine::Address::kMainAccumulator)) {
			g->accumulator = true;
			g->accumulatorDeferredShadow = accumulator[kAccumulatorDeferredShadow];
		}
		g->noSunShadowDir = Global<std::uint8_t>(Engine::Address::kNoSunShadowDir);
		const auto sunlitInterior = Extensions::SunCasters().sunlitInterior;
		g->sunlitInterior = g->noSunShadowDir && sunlitInterior && sunlitInterior();
		g->screenDoorFades = Global<std::uint8_t>(Engine::Address::kScreenDoorFades);
		g->fadesOn = Global<std::uint8_t>(Engine::Address::kFadesOn);
		g->fadeLodUpdates = Global<std::uint8_t>(Engine::Address::kFadeLodUpdates);
		g->fadeSpecialA = Global<float>(Engine::Address::kFadeSpecialA);
		g->fadeSpecialB = Global<float>(Engine::Address::kFadeSpecialB);
		g->fadeDistanceMult = Global<float>(Engine::Address::kFadeDistanceMult);
		g->fadeOutThreshold = Global<float>(Engine::Address::kFadeOutThreshold);
		g->fadeDefaultScale = Global<float>(Engine::Address::kFadeDefaultScale);
		g->metricScale = Global<float>(Engine::Address::kMetricScale);
		for (std::uint32_t type = 0; type < g->fadeTypeDivisors.size(); ++type)
			g->fadeTypeDivisors[type] = Global<float>(Engine::Address::kFadeTypeDivisors + type * 4);
		g->lodRadiusBase = Global<float>(kLodRadiusBase);
		g->lodExponentScale = Global<float>(kLodExponentScale);
		g->lodPowBase = Global<float>(kLodPowBase);
		if (const auto* camera = CS_ENGINE_READ(Camera, RE::Main::WorldRootCamera())) {
			g->eye = { camera->world.translate.x, camera->world.translate.y, camera->world.translate.z };
			g->lodAdjust = camera->GetRuntimeData2().lodAdjust;
		}
		CaptureExtrasInputs(g->landBlend, g->projectedGlobals);
		g->pipeline = std::make_shared<const GeometryPort::PipelineFrame>(GeometryPort::SamplePipelineFrame());
		Extensions::CaptureFrameGlobals(g->features);
		if (!g->loading) {
			// Numbered before the reads with a locked add, so a store whose event is numbered earlier is in them.
			g->cullHiddenSequence = SceneCapture::NextSequence();
			g->cullHidden.reserve(sortedNodes.size() + subtree.nodes.size());
			for (auto* sceneNode : CS_ENGINE_READ(ShaderManagerState, RE::BSShaderManager::State::GetSingleton()).shadowSceneNode) {
				const auto* graph = sceneNode ? sceneNode->GetRuntimeData().portalGraph : nullptr;
				if (!graph)
					continue;
				for (const auto& child : graph->alwaysRenderChildren)
					if (child)
						g->cullHidden.emplace_back(child.get(), Hidden(child.get()));
				if (graph->portalSharedNode)
					g->cullHidden.emplace_back(graph->portalSharedNode.get(), Hidden(graph->portalSharedNode.get()));
			}
			// Such as Reflection's player 3D and FirstPerson's skeleton.
			Extensions::CollectCullHidden(g->cullHidden);
			// The first CategoryRoot view's root while its toggle is on. The subtree machinery holds a single root.
			const RE::NiAVObject* subtreeRoot = nullptr;
			const auto& views = Extensions::Views();
			for (std::uint32_t i = 0; i < views.rootCount && !subtreeRoot; ++i) {
				const auto view = views.rootViews[i];
				if (!Extensions::ViewRegistered(view))
					continue;
				Api::ViewRootCapture root;
				Extensions::ViewEntryOf(view).captureRoot(root);
				subtreeRoot = root.root;
			}
			SortCullHidden(g->cullHidden);
			// The first-person members' chains read their bits from here, as of last frame's first-person cull point: the arms are hidden at the frame's
			// start while the engine draws them.
			if (SyncSubtree(subtreeRoot) && subtreeRoot) {
				const auto listed = static_cast<std::ptrdiff_t>(g->cullHidden.size());
				g->cullHidden.reserve(g->cullHidden.size() + subtree.nodes.size());
				for (const auto& node : subtree.nodes)
					if (node.key)
						g->cullHidden.emplace_back(node.key, CulledBit(node));
				if (std::exchange(subtree.capturedChanges, subtree.changes) != subtree.changes) {
					const std::span bits(g->cullHidden.begin() + listed, g->cullHidden.end());
					if (!std::ranges::equal(bits, capturedBits)) {
						capturedBits.assign(bits.begin(), bits.end());
						++rootBitsSerial;
					}
				}
				std::inplace_merge(g->cullHidden.begin(), g->cullHidden.begin() + listed, g->cullHidden.end());
				g->firstPersonGeometry = subtree.geometry;
			} else if (!capturedBits.empty()) {
				// The root is gone, and its members' own bits count again.
				capturedBits.clear();
				++rootBitsSerial;
			}
		}
		g->viewRootBits = rootBitsSerial;
		g->mapSequence = SceneCapture::NextSequence();
		g->mapHidesWorld = MapScene::HidesWorld();
		// Taken before the water update hides the player's current root for its faces.
		if (auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton())) {
			g->thirdPersonRoot = player->Get3D1(false);
			g->thirdPersonOwner = g->thirdPersonRoot ? g->thirdPersonRoot->GetUserData() : nullptr;
			const auto& snapshot = ::Snapshot::Building();
			g->thirdPersonHidden = g->thirdPersonRoot && snapshot && !snapshot->thirdPersonShown;
		}
		g->membershipWitness = MembershipWitness(*g);
		g->technique = SampleTechniqueInputs();
		g->shadowMaskHeld.copy_from(g->technique.shadowMask);  // the renderer's target holds it now, so it is alive
		g->material = MaterialPort::SampleFrame();
		return g;
	}

	void FrameGlobals::Adopt(std::shared_ptr<const FrameGlobals> a_globals)
	{
		if (a_globals)
			latest = std::move(a_globals);
	}

	void FrameGlobals::BeginGameHalf(std::shared_ptr<const FrameGlobals> a_globals)
	{
		gameHalf = std::move(a_globals);
		ofUpdate = gameHalf;
	}

	std::shared_ptr<const FrameGlobals> FrameGlobals::OfUpdate() { return ofUpdate; }

	void FrameGlobals::EndGameHalf() { gameHalf.reset(); }

	const FrameGlobals& FrameGlobals::Current()
	{
		if (scoped)
			return *scoped;
		if (gameHalf)
			return *gameHalf;
		// The thread that adopted it, or a loading screen's serving thread (its menu scene) or the main menu's frames, which take ownership inside
		// Renderer::Lock after it.
		if (!::FrameAnchors::IsRenderOwner())
			::RenderGraph::Fatal("the scene's frame globals", "a thread that has no frame's capture bound read them.");
		return *latest;
	}

	FrameGlobals::Scope::Scope(std::shared_ptr<const FrameGlobals> a_globals) :
		held(std::move(a_globals)),
		previous(scoped)
	{
		scoped = held.get();
	}

	FrameGlobals::Scope::~Scope() { scoped = previous; }
}
