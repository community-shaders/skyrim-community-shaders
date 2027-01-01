// FrameView's service of the coordinator's requests and its engine captures. Game thread, in the game half, since these read or write live
// engine state, but for PostAccumulateInputs on the render thread.

#include "SceneRenderer/Scene/FrameView/FrameView.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/Native.h"
#include "SceneRenderer/EngineAccess/Capture/GeometryRoots.h"
#include "SceneRenderer/EngineAccess/Capture/MapScene.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Extensions/AncestorValues.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Simulation/Publication.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Retire.h"
#include "Utils/Hash.h"
#include "Utils/Zones.h"

namespace SceneRenderer::Scene
{
	namespace
	{
		constexpr std::array<std::uint32_t, 4> kDrawnCategories{ 0 /*Actor*/, 3 /*Static*/, 4 /*Dynamic*/, 5 /*MultiBound*/ };

		/** @brief Skips null. */
		template <class Sink, class AddFn>
		class RootVisitor final : public Sink
		{
		public:
			explicit RootVisitor(AddFn& a_add) :
				add(a_add) {}
			void Add(RE::NiNode* a_root) override
			{
				if (a_root)
					add(a_root);
			}

		private:
			AddFn& add;
		};

		template <class AddFn>
		void ForEachGatheredRoot(AddFn&& a_add)
		{
			RootVisitor<Api::CategoryRootSink, std::remove_reference_t<AddFn>> visitor(a_add);
			for (const auto& roots : Extensions::RegisteredCategoryRoots())
				if (roots.gather)
					roots.gather(visitor);
		}

		/** @brief Only inside UnheldRootsScope. */
		template <class AddFn>
		void ForEachUnheldRoot(AddFn&& a_add)
		{
			const auto& unheld = Extensions::RegisteredUnheldRoots();
			if (!unheld.gather)
				return;
			RootVisitor<Api::UnheldRootSink, std::remove_reference_t<AddFn>> visitor(a_add);
			unheld.gather(visitor);
		}

		/** @brief Keeps the unheld roots' owner from removing any between their gather and their mirror pushes. */
		class UnheldRootsScope
		{
		public:
			UnheldRootsScope() = default;
			~UnheldRootsScope()
			{
				if (entered)
					unheld.leave();
			}
			UnheldRootsScope(const UnheldRootsScope&) = delete;
			UnheldRootsScope& operator=(const UnheldRootsScope&) = delete;

			void Enter()
			{
				if (unheld.gather && !entered) {
					unheld.enter();
					entered = true;
				}
			}

		private:
			const Api::UnheldRootsContribution& unheld = Extensions::RegisteredUnheldRoots();
			bool entered = false;
		};

		template <class Mix>
		void MixViewRootInputs(Mix&& a_mix)
		{
			const auto& views = Extensions::Views();
			for (std::uint32_t i = 0; i < views.rootCount; ++i) {
				const auto view = views.rootViews[i];
				if (!Extensions::ViewRegistered(view))
					continue;
				Api::ViewRootCapture capture;
				Extensions::ViewEntryOf(view).captureRoot(capture);
				for (std::uint32_t n = 0; n < capture.inputCount; ++n)
					a_mix(capture.inputs[n]);
			}
		}

		/** @brief For a worldspace that keeps its rooms on itself, such as the Karthspire's: the engine moves its cells' references there. */
		RE::BSPortalGraph* WorldspaceGraph(const RE::TES& a_tes)
		{
			const auto* world = a_tes.interiorCell ? nullptr : a_tes.GetRuntimeData2().worldSpace;
			return world ? world->portalGraph.get() : nullptr;
		}

		/** @brief The 3D of the worldspace's sky cell, which is not in the grid and holds thousands of objects. Null in an interior. */
		RE::NiNode* SkyCell3D(const RE::TES& a_tes)
		{
			auto* world = a_tes.interiorCell ? nullptr : a_tes.GetRuntimeData2().worldSpace;
			auto* cell = world ? world->GetSkyCell() : nullptr;
			auto* loaded = cell ? cell->GetRuntimeData().loadedData : nullptr;
			return loaded ? loaded->cell3D.get() : nullptr;
		}

		/** @brief The inputs cheap enough to compare every frame. */
		std::uint64_t CategoryInputs()
		{
			Util::Fnv1a hash;
			const auto& views = Extensions::Views();
			std::uint32_t listing = 0;
			for (std::uint32_t i = 0; i < views.rootCount; ++i)
				listing |= Extensions::ViewRegistered(views.rootViews[i]) ? 1u << i : 0u;
			hash.Mix(listing);
			for (const auto& roots : Extensions::RegisteredCategoryRoots())
				if (roots.root)
					hash.Mix(roots.root());
			ForEachGatheredRoot([&hash](RE::NiNode* a_root) { hash.Mix(a_root); });
			if (const auto& unheld = Extensions::RegisteredUnheldRoots(); unheld.owner)
				hash.Mix(unheld.owner());
			if (auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton())) {
				hash.Mix(tes->objRoot);
				hash.Mix(tes->interiorCell);
				if (const auto* graph = WorldspaceGraph(*tes)) {
					hash.Mix(graph);
					hash.Mix(graph->rooms.size());
					hash.Mix(graph->alwaysRenderChildren.size());
				}
				const auto* grid = tes->gridCells;
				hash.Mix(grid);
				if (grid) {
					hash.Mix((static_cast<std::uint64_t>(grid->unk08) << 32) | grid->unk0C);
					hash.Mix(grid->length);
					hash.Mix(grid->cells);
				}
			}
			MixViewRootInputs([&hash](const void* a_input) { hash.Mix(a_input); });
			return hash.value;
		}

		/**
		 * @brief Folds in everything CaptureCategories reads to find nodes, since geometry under a missed node is never tracked. Not a cell that is
		 * loaded but not attached: the capture takes its nodes only for the world map (CategoryCapture::mapHidden), and following each would
		 * capture again for every cell that streams in.
		 */
		std::uint64_t ReadCategorySignature(std::vector<const void*>* a_watch)
		{
			Util::Fnv1a hash;
			auto mix = [&hash](const void* a_value) { hash.Mix(a_value); };
			auto watch = [a_watch](const void* a_node) {
				if (a_watch && a_node)
					a_watch->push_back(a_node);
			};
			auto mixGraph = [&](const RE::BSPortalGraph* a_graph) {
				mix(a_graph);
				if (!a_graph)
					return;
				hash.Mix(a_graph->rooms.size());
				for (const auto& room : a_graph->rooms)
					mix(room.get());
				mix(a_graph->portalSharedNode.get());
				watch(a_graph->portalSharedNode.get());
				hash.Mix(a_graph->alwaysRenderChildren.size());
				for (const auto& child : a_graph->alwaysRenderChildren) {
					mix(child.get());
					mix(child ? child->parent : nullptr);
					watch(child.get());
				}
			};
			auto mixCell = [&](RE::TESObjectCELL* a_cell) {
				mix(a_cell);
				if (!a_cell || !a_cell->IsAttached())
					return;
				auto* loaded = a_cell->GetRuntimeData().loadedData;
				mix(loaded);
				RE::NiNode* cell3D = loaded ? loaded->cell3D.get() : nullptr;
				mix(cell3D);
				if (cell3D) {
					hash.Mix(cell3D->GetChildren().size());
					watch(cell3D);
					watch(cell3D->parent);
				}
				mixGraph(loaded ? loaded->portalGraph.get() : nullptr);
			};
			if (auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton())) {
				if (auto* objRoot = tes->objRoot)
					hash.Mix(objRoot->GetChildren().size());
				mix(tes->objRoot);
				watch(tes->objRoot);
				for (const auto& roots : Extensions::RegisteredCategoryRoots())
					if (roots.root)
						mix(roots.root());
				ForEachGatheredRoot([&mix](RE::NiNode* a_root) { mix(a_root); });
				MixViewRootInputs(mix);
				mix(tes->interiorCell);
				mixGraph(WorldspaceGraph(*tes));
				Engine::ForEachLoadedCell(*tes, mixCell);
				if (auto* skyCell = SkyCell3D(*tes)) {
					mix(skyCell);
					hash.Mix(skyCell->GetChildren().size());
					watch(skyCell);
				}
			}
			if (const auto& unheld = Extensions::RegisteredUnheldRoots(); unheld.owner)
				mix(unheld.owner());
			// Also without a loaded cell.
			for (auto* sceneNode : CS_ENGINE_READ(ShaderManagerState, RE::BSShaderManager::State::GetSingleton()).shadowSceneNode)
				watch(sceneNode);
			return hash.value;
		}

		struct CategoryWatch
		{
			bool read = false;
			std::uint64_t edits = 0, inputs = 0, signature = 0;
			std::uint64_t unheldEdits = 0;  // at the last gather
		} categoryWatch;

		std::uint64_t RefreshCategorySignature(bool a_force)
		{
			// Before the read, so an edit during it makes the next frame read again.
			auto& watch = categoryWatch;
			const std::uint64_t edits = SceneTracker::CategoryEdits();
			const std::uint64_t inputs = CategoryInputs();
			if (a_force || !watch.read || edits != watch.edits || inputs != watch.inputs) {
				std::vector<const void*> watched;
				watch.signature = ReadCategorySignature(&watched);
				SceneTracker::WatchCategoryNodes(std::move(watched));
				const auto& unheld = Extensions::RegisteredUnheldRoots();
				SceneTracker::WatchUnheldOwner(unheld.owner ? unheld.owner() : nullptr);
				watch.read = true;
				watch.edits = edits;
				watch.inputs = inputs;
			}
			return watch.signature;
		}

		/**
		 * @brief The particle manager's master systems. The engine frees a master whose count drops below 3, so the capture keeps no reference
		 * past its first application. Gathered first, so a root that another list names stays unheld.
		 */
		void GatherUnheldRoots(CategoryCapture& a_capture)
		{
			const auto add = [&](RE::NiNode* a_root) {
				a_capture.nodes.insert(a_root);
				a_capture.roots.try_emplace(a_root, CategoryCapture::Root{ {}, a_root, a_root });
				a_capture.unheld.insert(a_root);
				a_capture.pins.emplace_back(a_root);
			};
			ForEachUnheldRoot(add);
			a_capture.geometryRoots = GeometryRoots::Take();
			for (const auto& root : a_capture.geometryRoots)
				add(root.get());
		}

		/** @brief Only inside UnheldRootsScope. */
		void GatherCategoryNodes(CategoryCapture& a_capture)
		{
			auto& current = a_capture.nodes;
			auto& currentRoots = a_capture.roots;

			GatherUnheldRoots(a_capture);

			auto addGraph = [&](RE::BSPortalGraph* a_graph) {
				if (!a_graph)
					return;
				for (auto& room : a_graph->rooms) {
					if (room)
						current.insert(room.get());
				}
				if (auto* shared = a_graph->portalSharedNode.get()) {
					current.insert(shared);
					// Parentless references, such as Bleak Falls Barrow's chamber pieces. Held, so one that leaves the list can still be walked.
					for (const auto& child : a_graph->alwaysRenderChildren) {
						if (child && !child->parent)
							currentRoots.try_emplace(child.get(), CategoryCapture::Root{ child, shared, child.get() });
					}
				}
			};
			auto addMapHidden = [&](RE::NiNode& a_cell3D) {
				auto& children = a_cell3D.GetChildren();
				for (const auto index : MapScene::kHiddenCategories)
					if (index < children.free_idx() && children[index])
						a_capture.mapHidden.insert(children[index].get());
			};
			auto addCell = [&](RE::TESObjectCELL* a_cell) {
				auto* loaded = a_cell ? a_cell->GetRuntimeData().loadedData : nullptr;
				if (!loaded || !loaded->cell3D)
					return;
				auto& children = loaded->cell3D->GetChildren();
				// Also for a cell that is not attached yet, whose land is in the scene through the cell's own node.
				addMapHidden(*loaded->cell3D);
				if (!a_cell->IsAttached())
					return;
				for (auto category : kDrawnCategories) {
					const auto index = static_cast<std::uint16_t>(category);
					if (index < children.free_idx() && children[index]) {
						if (auto* node = children[index]->AsNode())
							current.insert(node);
					}
				}
				// The engine moves references out of the category nodes into multibounds and portal graph rooms.
				if (auto* multiBound = loaded->multiBoundNode.get())
					current.insert(multiBound);
				addGraph(loaded->portalGraph.get());
			};

			if (auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton())) {
				if (auto* objRoot = tes->objRoot) {
					for (auto& child : Engine::Children(*objRoot)) {
						if (auto* multiBound = child ? netimmerse_cast<RE::BSMultiBoundNode*>(child.get()) : nullptr)
							current.insert(multiBound);
					}
				}
				for (const auto& roots : Extensions::RegisteredCategoryRoots()) {
					auto* root = roots.root ? roots.root() : nullptr;
					if (root)
						current.insert(root);
					a_capture.listedRoots.push_back(root);
				}
				ForEachGatheredRoot([&current](RE::NiNode* a_root) { current.insert(a_root); });
				addGraph(WorldspaceGraph(*tes));
				Engine::ForEachLoadedCell(*tes, addCell);
				// The map hides it too.
				if (auto* skyCell = SkyCell3D(*tes))
					addMapHidden(*skyCell);
			}
			// The first-person skeleton (PlayerCharacter +0x8F8) has no parent. As a category node its equipment's attaches come as events. Its
			// kHidden is view-scoped, so ClassifyFrame stops at it.
			{
				const auto& views = Extensions::Views();
				for (std::uint32_t i = 0; i < views.rootCount; ++i) {
					const auto view = views.rootViews[i];
					if (!Extensions::ViewRegistered(view))
						continue;
					Api::ViewRootCapture root;
					Extensions::ViewEntryOf(view).captureRoot(root);
					if (auto* node = root.root) {
						current.insert(node);
						currentRoots.try_emplace(node, CategoryCapture::Root{ RE::NiPointer<RE::NiAVObject>(node), node, node });
						a_capture.viewRoots[view.index] = node;
					}
				}
			}
		}

		/** @brief For a change of the unheld roots alone, which walks no cell or portal graph. */
		void DeriveUnheldCapture(const CategoryCapture& a_previous, CategoryCapture& a_out)
		{
			a_out.viewRoots = a_previous.viewRoots;
			a_out.listedRoots = a_previous.listedRoots;
			a_out.mapHidden = a_previous.mapHidden;
			GatherUnheldRoots(a_out);
			for (auto* node : a_previous.nodes)
				if (!a_previous.unheld.contains(node))
					a_out.nodes.insert(node);
			for (const auto& [root, entry] : a_previous.roots)
				if (!a_previous.unheld.contains(root))
					a_out.roots.try_emplace(root, entry);
		}

		/**
		 * @brief Pushes new parentless roots and detaches gone ones, for the mirror only. Each is read and pushed at once, since other threads
		 * attach and detach meanwhile. A gone unheld root is left to its own hooked detach.
		 */
		void PushCategoryRootsHeld(const CategoryCapture& a_capture, const CategoryCapture* a_previous)
		{
			const auto& currentRoots = a_capture.roots;
			auto& tracker = SceneTracker::Get();
			std::vector<const void*> roots;
			roots.reserve(currentRoots.size());
			const auto followed = [&](const RE::NiAVObject* a_root) {
				return std::ranges::contains(a_capture.geometryRoots, a_root, [](const auto& a_held) -> const RE::NiAVObject* { return a_held.get(); });
			};
			for (const auto& [root, entry] : currentRoots)
				if (!followed(root))
					roots.push_back(root);
			SceneCapture::SetDrawnRoots(roots);
			if (a_previous)
				for (const auto& [root, entry] : a_previous->roots)
					if (!currentRoots.contains(root) && entry.root) {
						auto* event = new SceneTracker::Event{};
						event->type = SceneTracker::EventType::Detached;
						event->detachedRoot = root;
						event->sequence = SceneCapture::NextSequence();
						tracker.PushCaptured(event);
					}
			for (const auto& [root, entry] : currentRoots)
				if ((!a_previous || !a_previous->roots.contains(root)) && !followed(root))
					if (auto records = SceneCapture::CaptureAttached(*root)) {
						auto* event = new SceneTracker::Event{};
						event->type = SceneTracker::EventType::Attached;
						// Named as an attach's is, so a pass that drains this before the category capture keeps the pins of the subtree.
						event->node.reset(const_cast<RE::NiAVObject*>(root));
						event->captured = std::move(records);
						tracker.PushCaptured(event, root);
					}
		}
		void PushCategoryRoots(const CategoryCapture& a_capture, const CategoryCapture* a_previous)
		{
			SceneCapture::HoldSequence("the parentless roots' capture", nullptr, [&] { PushCategoryRootsHeld(a_capture, a_previous); });
		}
	}

	void FrameView::ServeFrameRequests()
	{
		DCLF_ZONE("CS.DCLF.FrameRequests");
		{
			std::vector<std::shared_ptr<SwitchCatchUp>> requests;
			channels.switchCatchUps.Drain([&requests](std::shared_ptr<SwitchCatchUp>&& a_request) {
				if (a_request)
					requests.push_back(std::move(a_request));
			});
			for (const auto& request : requests)
				CatchUpSwitches(*request);
		}
		channels.attachRetakes.Drain([](AttachRetake&& a_retake) {
			SceneCapture::HoldSequence("an attach's second capture", a_retake.root.get(), [&] {
				auto* node = a_retake.root.get();
				if (SceneCapture::InWorld(node))
					for (RE::NiAVObject* at = node; at; at = at->parent)  // lifetime-ok: in the world, under the held root
						if (at == a_retake.missing) {
							node = at;
							break;
						}
				// Out of the world, the event has no capture and the mirror drops the root's records.
				SceneTracker::Get().PushAttached(node, node->parent);  // lifetime-ok: as above
				// The game may have taken it out since the test, and its detach found no geometry root to take out.
				if (!SceneCapture::InWorld(node))
					GeometryRoots::Leaving(*node);
			});
		});
		{
			// A detach can take a category node before the signature sees its cell go.
			const bool detached = channels.categoryDetachSeen.exchange(false, std::memory_order_acq_rel);
			CaptureCategories(std::exchange(categoryCapturePending, false) || detached);
			DCLF::Diagnostics::Notify<DCLF::Diagnostics::ScenePoint::MirrorProbePoint>();
		}
	}

	void FrameView::CatchUpSwitches(const SwitchCatchUp& a_request)
	{
		DCLF_ZONE("CS.DCLF.Ingest.SwitchCatchUps");
		// Makes the write of NiSwitchNode::OnVisible, so it reads the held switch's state as a hook does.
		for (const auto& node : a_request) {
			auto* switchNode = node ? node->AsSwitchNode() : nullptr;
			if (!switchNode)
				continue;
			if (!CatchUpSwitch(*switchNode)) {
				// The engine's own update may have made the child current first, as for a harvested plant, and raises no event. So this does what the
				// event's handler does: the child stays out of the scene until its placements are published and the mirror has the switch.
				if (const auto selection = Engine::SelectionOf(*switchNode, Engine::ReadSwitch(*switchNode)); selection.child && selection.current) {
					ScenePublish::PublishPlacementsUnder(selection.child);
					WriterPublish::OnSubtreeUpdated(selection.child);
				}
				PushSwitch(switchNode);
			}
		}
	}

	bool FrameView::CatchUpSwitch(RE::NiSwitchNode& a_switch)
	{
		// The write of NiSwitchNode::OnVisible, which the native cull leaves out. SWF raises SWF_HOOK_SWITCH_CHILD_UPDATE for it, whose handler
		// (SceneEvents) publishes the child's placements.
		const auto selection = Engine::SelectionOf(a_switch, Engine::ReadSwitch(a_switch));
		if (!selection.child || selection.current)
			return false;
		const auto* api = SceneWriter::Api();
		return api && api->Write(SWF_WRITE_SWITCH_CHILD_CURRENT, &a_switch, 0) == SWF_OK;
	}

	void FrameView::LeaveWorldCategories()
	{
		// No world frame captures the empty set, and the last capture would keep the world's cells tracked and its nodes held.
		auto capture = std::make_shared<CategoryCapture>();
		capture->generation = ++categoryCaptures;
		SceneCoverage::SetCategories({});
		channels.categoryPosted.Post(std::make_unique<std::shared_ptr<const CategoryCapture>>(capture));
		WakeScenePass(SceneWake::Capture);
		// The engine lane lets go of the held captures' nodes on the main thread.
		for (auto& held : categoryCapturesHeld)
			Snapshot::Retire::PushOwner(std::move(held));
		categoryCapturesHeld.clear();
		categoryCapturesHeld.push_back(capture);
		categoryCapture = std::move(capture);
		loadSinceCapture = true;
	}

	void FrameView::CaptureCategories(bool a_force)
	{
		// The signature is read again only after a watched edit or an input move. The unheld roots change every few frames apart from it.
		DCLF_ZONE("CS.DCLF.Ingest.CaptureCategories");
		SceneTracker::RetireCategoryNodes();
		// The coordinator dropped its copy before it moved the generation, so the references are released here.
		const std::uint64_t applied = channels.categoryAppliedGeneration.load(std::memory_order_acquire);
		while (categoryCapturesHeld.size() > 1 && categoryCapturesHeld.front()->generation < applied) {
			// Perhaps the last reference to a root and its meshes, which are freed on the main thread.
			if (!categoryCapturesHeld.front()->geometryRoots.empty())
				Snapshot::Retire::PushOwner(std::move(categoryCapturesHeld.front()));
			categoryCapturesHeld.pop_front();
		}
		// Otherwise the captured cells' nodes would be held until the next cell change.
		const std::uint64_t pinsReleased = channels.categoryPinsReleased.load(std::memory_order_acquire);
		for (const auto& held : categoryCapturesHeld)
			if (held->generation <= pinsReleased && !held->pins.empty())
				std::exchange(held->pins, {});
		const std::uint64_t signature = RefreshCategorySignature(a_force);
		// Before the gather, so an edit during it counts as new.
		const std::uint64_t unheldEdits = SceneTracker::UnheldEdits();
		const bool full = a_force || loadSinceCapture || !categoryCapture || signature != categoryCapture->signature;
		if (!full && unheldEdits == categoryWatch.unheldEdits)
			return;
		categoryWatch.unheldEdits = unheldEdits;
		UnheldRootsScope unheldScope;
		unheldScope.Enter();
		auto capture = std::make_shared<CategoryCapture>();
		capture->generation = ++categoryCaptures;
		capture->signature = signature;
		if (full) {
			GatherCategoryNodes(*capture);
		} else {
			DeriveUnheldCapture(*categoryCapture, *capture);
		}
		capture->held.reserve(capture->nodes.size());
		for (auto* node : capture->nodes)
			if (!capture->unheld.contains(node))
				capture->held.emplace_back(node);
		PushCategoryRoots(*capture, categoryCapture.get());
		std::vector<const void*> keys(capture->nodes.begin(), capture->nodes.end());
		for (const auto& [root, entry] : capture->roots)
			keys.push_back(root);
		SceneCoverage::SetCategories(std::move(keys));
		// After the roots' pushes, so the pass that takes it has drained them. A new node's content comes from the mirror, its references from the
		// record pins (Coordinator::PinRecords).
		channels.categoryPosted.Post(std::make_unique<std::shared_ptr<const CategoryCapture>>(capture));
		WakeScenePass(SceneWake::Capture);
		categoryCapturesHeld.push_back(capture);
		categoryCapture = std::move(capture);
		loadSinceCapture = false;
	}

	void FrameView::PostAccumulateInputs()
	{
		DCLF_ZONE("CS.DCLF.Accumulate.Inputs");
		PostAncestorMap();
	}

	void FrameView::PostAncestorMap()
	{
		// Light Limit Fix swaps its map at its own point, so a copy is posted.
		if (!Api::AncestorValueOn())
			return;
		const std::uint64_t generation = Api::AncestorMapGeneration();
		if (generation == ancestorMapPostedGeneration)
			return;
		auto map = std::make_shared<Extensions::AncestorValueMap>();
		Api::AncestorMapSink sink(*map);
		Api::FillAncestorMap(sink);
		auto input = std::make_unique<AncestorMapInput>();
		input->map = std::move(map);
		input->generation = generation;
		channels.ancestorMapPosted.Post(std::move(input));
		ancestorMapPostedGeneration = generation;
	}

	void FrameView::CaptureLightingShader()
	{
		// AE 415094. Read before the frame inputs' post, so the scene lane reads only what was set before it.
		if (EngineShaders::Lighting())
			return;
		static const REL::Relocation<RE::BSShader**> lightingShader{ REL::Offset(Engine::Address::kLightingShader) };
		if (auto* shader = *lightingShader.get(); shader && shader->shaderType.get() == RE::BSShader::Type::Lighting)
			EngineShaders::SetLighting(shader);
	}
}
