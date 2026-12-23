// FrameView's service of the coordinator's requests and its engine captures: switch catch-ups, fade node and material requests,
// the category capture and the mirror's capture requests. Render thread, since everything here reads or writes live engine state.

#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/FrameView/CoverageCheck.h"

#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "Utils/Zones.h"
#include "RenderGraph/Fatal.h"
#include "Utils/Hash.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/EngineAccess/RenderThreadBudget.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Simulation/Publication.h"
#include "Snapshot/CopyGroup.h"
#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "SceneRenderer/Runtime/SceneScheduler.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Extensions/AncestorValues.h"
#include "Snapshot/EngineReads.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/WorldPass.h"
#include "StallProbe.h"

namespace SceneRenderer::Scene
{
	namespace
	{
		// The Actor node holds an exterior's actors. It is walked whatever the actors' toggle says, since ClassifyFrame decides that live.
		constexpr std::array<std::uint32_t, 4> kDrawnCategories{ 0 /*Actor*/, 3 /*Static*/, 4 /*Dynamic*/, 5 /*MultiBound*/ };

		constexpr std::uint32_t kObjectClasses = static_cast<std::uint32_t>(Api::ObjectClass::Count);

		/** @brief One bit per object class taken that lists a category root, by categoryRoot or categoryRoots. */
		std::uint32_t RootListing()
		{
			const auto& roots = Extensions::RegisteredCategoryRoots();
			const auto& gathers = Extensions::RegisteredCategoryRootGathers();
			std::uint32_t listing = 0;
			for (std::uint32_t c = 0; c < kObjectClasses; ++c)
				if ((roots[c] || gathers[c]) && Extensions::ObjectClassOn(static_cast<Api::ObjectClass>(c)))
					listing |= 1u << c;
			return listing;
		}

		template <class AddFn>
		class CategoryRootVisitor final : public Api::CategoryRootSink
		{
		public:
			explicit CategoryRootVisitor(AddFn& a_add) :
				add(a_add) {}
			void Add(RE::NiNode* a_root) override
			{
				if (a_root)
					add(a_root);
			}

		private:
			AddFn& add;
		};

		/** @brief Every root the classes in a_listing gather through categoryRoots. Render thread. */
		template <class AddFn>
		void ForEachGatheredRoot(std::uint32_t a_listing, AddFn&& a_add)
		{
			const auto& gathers = Extensions::RegisteredCategoryRootGathers();
			for (std::uint32_t c = 0; c < kObjectClasses; ++c)
				if ((a_listing & (1u << c)) && gathers[c]) {
					CategoryRootVisitor<std::remove_reference_t<AddFn>> visitor(a_add);
					gathers[c](visitor);
				}
		}

		template <class AddFn>
		class UnheldRootVisitor final : public Api::UnheldRootSink
		{
		public:
			explicit UnheldRootVisitor(AddFn& a_add) :
				add(a_add) {}
			void Add(RE::NiNode* a_root) override
			{
				if (a_root)
					add(a_root);
			}

		private:
			AddFn& add;
		};

		/** @brief The caller must be inside UnheldRootsScope. */
		template <class AddFn>
		void ForEachUnheldRoot(AddFn&& a_add)
		{
			const auto& unheld = Extensions::RegisteredUnheldRoots();
			if (!unheld.gather)
				return;
			UnheldRootVisitor<std::remove_reference_t<AddFn>> visitor(a_add);
			unheld.gather(visitor);
		}

		/** @brief Keeps the unheld roots' owner from removing roots between their gather and their mirror pushes. */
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

		/**
		 * @brief The exterior's own portal graph. A worldspace such as the Karthspire's keeps its rooms on itself: its cells have no graph,
		 * and the engine moves their references into those rooms as the cells attach.
		 */
		RE::BSPortalGraph* WorldspaceGraph(const RE::TES& a_tes)
		{
			const auto* world = a_tes.interiorCell ? nullptr : a_tes.GetRuntimeData2().worldSpace;
			return world ? world->portalGraph.get() : nullptr;
		}

		/** @brief The signature inputs that cost O(1) to read, compared every frame. The rest is read only after a watched edit or a change here. */
		std::uint64_t CategoryInputs()
		{
			Util::Fnv1a hash;
			const auto& views = Extensions::Views();
			std::uint32_t listing = RootListing();
			for (std::uint32_t i = 0; i < views.rootCount; ++i)
				listing |= Extensions::ViewRegistered(views.rootViews[i]) ? 1u << (kObjectClasses + i) : 0u;
			hash.Mix(listing);
			for (const auto root : Extensions::RegisteredCategoryRoots())
				if (root)
					hash.Mix(root());
			ForEachGatheredRoot(listing, [&hash](RE::NiNode* a_root) { hash.Mix(a_root); });
			if (const auto& unheld = Extensions::RegisteredUnheldRoots(); unheld.owner)
				hash.Mix(unheld.owner());
			if (auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton())) {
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
		 * @brief A cheap check that the category nodes may have changed. A missed change means geometry under a new node is never tracked,
		 * so it folds in everything CaptureCategories reads to find nodes.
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
			if (auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton())) {
				if (auto* objRoot = tes->objRoot)
					hash.Mix(objRoot->GetChildren().size());
				mix(tes->objRoot);
				watch(tes->objRoot);
				const std::uint32_t rootListing = RootListing();
				const auto& roots = Extensions::RegisteredCategoryRoots();
				for (std::uint32_t c = 0; c < kObjectClasses; ++c)
					if (roots[c])
						mix(rootListing & (1u << c) ? roots[c]() : nullptr);
				ForEachGatheredRoot(rootListing, [&mix](RE::NiNode* a_root) { mix(a_root); });
				hash.Mix(rootListing);
				MixViewRootInputs(mix);
				mix(tes->interiorCell);
				mixGraph(WorldspaceGraph(*tes));
				Engine::ForEachLoadedCell(*tes, mixCell);
			}
			if (const auto& unheld = Extensions::RegisteredUnheldRoots(); unheld.owner)
				mix(unheld.owner());
			// Watched whether or not a cell is loaded yet.
			for (auto* sceneNode : CS_ENGINE_READ(ShaderManagerState, CapturePoint, RE::BSShaderManager::State::GetSingleton()).shadowSceneNode)
				watch(sceneNode);
			return hash.value;
		}

		struct CategoryWatch
		{
			bool read = false;
			std::uint64_t edits = 0, inputs = 0, signature = 0;
			std::uint64_t unheldEdits = 0;  // SceneTracker::UnheldEdits at the last gather of the unheld roots
		} categoryWatch;

		/** @brief Read again on a forced capture, a watched edit or a moved input. */
		std::uint64_t RefreshCategorySignature(bool a_force)
		{
			// Take the edits first. An edit made during the read moves them again, and the next frame reads again.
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
		 * @brief The particle manager's master particle systems. The engine frees a master whose count drops below 3, so the capture
		 * keeps no reference past its first application. Gathered before any other list, so a root another list names stays unheld.
		 */
		void GatherUnheldRoots(CategoryCapture& a_capture)
		{
			ForEachUnheldRoot([&](RE::NiNode* a_root) {
				a_capture.nodes.insert(a_root);
				a_capture.roots.try_emplace(a_root, CategoryCapture::Root{ {}, a_root, a_root });
				a_capture.unheld.insert(a_root);
				a_capture.pins.emplace_back(a_root);
			});
		}

		/** @brief Must run inside UnheldRootsScope. */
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
					// Parentless references the graph draws, such as Bleak Falls Barrow's chamber pieces. Held, so a root that leaves the list can still be walked.
					for (const auto& child : a_graph->alwaysRenderChildren) {
						if (child && !child->parent)
							currentRoots.try_emplace(child.get(), CategoryCapture::Root{ child, shared, child.get() });
					}
				}
			};
			auto addCell = [&](RE::TESObjectCELL* a_cell) {
				if (!a_cell || !a_cell->IsAttached())
					return;
				auto* loaded = a_cell->GetRuntimeData().loadedData;
				if (!loaded || !loaded->cell3D)
					return;
				auto& children = loaded->cell3D->GetChildren();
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

			if (auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton())) {
				if (auto* objRoot = tes->objRoot) {
					for (auto& child : Engine::Children(*objRoot)) {
						if (auto* multiBound = child ? netimmerse_cast<RE::BSMultiBoundNode*>(child.get()) : nullptr)
							current.insert(multiBound);
					}
				}
				// A root two classes list is one node.
				if (const std::uint32_t rootListing = RootListing()) {
					const auto& roots = Extensions::RegisteredCategoryRoots();
					for (std::uint32_t c = 0; c < kObjectClasses; ++c)
						if ((rootListing & (1u << c)) && roots[c])
							if (auto* root = roots[c]()) {
								current.insert(root);
								a_capture.classRoots[c] = root;
							}
					ForEachGatheredRoot(rootListing, [&current](RE::NiNode* a_root) { current.insert(a_root); });
				}
				addGraph(WorldspaceGraph(*tes));
				Engine::ForEachLoadedCell(*tes, addCell);
			}
			// The first-person skeleton (PlayerCharacter +0x8F8) has no parent. As a category node and parentless root, its equipment attaches
			// reach the tracker as events. Its kHidden is view-scoped, so ClassifyFrame stops at it.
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

		/** @brief A capture that differs from a_previous only by its unheld roots. No cell or portal graph is walked. */
		void DeriveUnheldCapture(const CategoryCapture& a_previous, CategoryCapture& a_out)
		{
			a_out.viewRoots = a_previous.viewRoots;
			a_out.classRoots = a_previous.classRoots;
			GatherUnheldRoots(a_out);
			for (auto* node : a_previous.nodes)
				if (!a_previous.unheld.contains(node))
					a_out.nodes.insert(node);
			for (const auto& [root, entry] : a_previous.roots)
				if (!a_previous.unheld.contains(root))
					a_out.roots.try_emplace(root, entry);
		}

		/**
		 * @brief Pushes new parentless roots and detaches gone ones onto the tracker's stack, mirror-only. Each is read and pushed at once,
		 * since other threads attach and detach while the copy group runs. A gone unheld root is left to its own hooked detach.
		 */
		void PushCategoryRoots(const CategoryCapture& a_capture, const CategoryCapture* a_previous, std::uint64_t& a_records, std::uint64_t& a_captures)
		{
			const auto& currentRoots = a_capture.roots;
			auto& tracker = SceneTracker::Get();
			const SceneCapture::SequenceHold hold;  // until the captures' pushes
			std::vector<const void*> roots;
			roots.reserve(currentRoots.size());
			for (const auto& [root, entry] : currentRoots)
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
				if (!a_previous || !a_previous->roots.contains(root))
					if (auto records = SceneCapture::CaptureAttached(*root)) {
						a_records += records->nodes.size();
						++a_captures;
						auto* event = new SceneTracker::Event{};
						event->type = SceneTracker::EventType::Attached;
						// Named as an attach's is: a scene pass can drain this before the category capture is posted, and the coordinator then
						// keeps the pins of the named root's subtree for the pass that walks it.
						event->node.reset(const_cast<RE::NiAVObject*>(root));
						event->captured = std::move(records);
						tracker.PushCaptured(event, root);
					}
		}
	}

	void FrameView::ServeFrameRequests()
	{
		DCLF_ZONE("CS.DCLF.FrameRequests");
		RenderThreadBudget::Part budget(RenderThreadBudget::Bucket::SceneCaptures);
		// Engine writes, before the culls. The requests' references are dropped here on the render thread.
		{
			const StallProbe::SlowScope slow("dclf: switch catch-ups", nullptr, 1000);
			std::vector<std::shared_ptr<SwitchCatchUp>> requests;
			channels.switchCatchUps.Drain([&requests](std::shared_ptr<SwitchCatchUp>&& a_request) {
				if (a_request)
					requests.push_back(std::move(a_request));
			});
			for (const auto& request : requests)
				CatchUpSwitches(*request);
		}
		channels.attachRetakes.Drain([](AttachRetake&& a_retake) {
			const SceneCapture::SequenceHold hold;
			auto* node = a_retake.root.get();
			if (SceneCapture::InWorld(node))
				for (RE::NiAVObject* at = node; at; at = at->parent)  // lifetime-ok: in the world, under the held root
					if (at == a_retake.missing) {
						node = at;
						break;
					}
			// Out of the world, the root's event carries no capture and the mirror lets go of its records.
			SceneTracker::Get().PushAttached(node, node->parent);  // lifetime-ok: as above
		});
		{
			// Forced after a detach, which can take a category node before the signature sees its cell go, or after a load.
			const bool detached = channels.categoryDetachSeen.exchange(false, std::memory_order_acq_rel);
			const StallProbe::SlowScope slow("dclf: category capture", nullptr, 1000);
			CaptureCategories(std::exchange(categoryCapturePending, false) || detached);
			DCLF::Diagnostics::Notify<DCLF::Diagnostics::ScenePoint::MirrorProbePoint>();
		}
		// Native's game half leaves the draw families' mirrors to its renders (FrameDriver::BeginFrame): their commits read them.
		if (!t_gameHalf)
			Extensions::ServeDrawFamilies(SceneStep());
	}

	void FrameView::CatchUpSwitches(const SwitchCatchUp& a_request)
	{
		DCLF_ZONE("CS.DCLF.Ingest.SwitchCatchUps");
		// The write NiSwitchNode::OnVisible makes, in the game half: its own writer, so it reads the held switch's
		// state here. The coordinator listed the switches and judged them in the world from its mirror.
		const Engine::LiveReads::HookScope hook;
		const auto start = std::chrono::steady_clock::now();
		std::uint64_t caughtUp = 0;
		for (const auto& node : a_request) {
			auto* switchNode = node ? node->AsSwitchNode() : nullptr;
			if (!switchNode)
				continue;
			if (CatchUpSwitch(*switchNode))
				++caughtUp;
			else
				// The engine's own update of the switch may have made the child current first, and it raises no event. Until the mirror
				// has it the child stays out of the scene. The catch-up's event pushes the switch itself.
				PushSwitch(switchNode);
		}
		channels.catchUps.fetch_add(caughtUp, std::memory_order_relaxed);
		channels.catchUpNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
			std::memory_order_relaxed);
	}

	bool FrameView::CatchUpSwitch(RE::NiSwitchNode& a_switch)
	{
		// NiSwitchNode::OnVisible's write, which native's cull leaves out. SWF makes it and raises SWF_HOOK_SWITCH_CHILD_UPDATE as for the
		// engine's cull, whose handler (SceneEvents) publishes the child's placements.
		const auto selection = Engine::SelectionOf(a_switch, Engine::ReadSwitch(a_switch));
		if (!selection.child || selection.current)
			return false;
		const auto* api = SceneWriter::Api();
		return api && api->Write(SWF_WRITE_SWITCH_CHILD_CURRENT, &a_switch, 0) == SWF_OK;
	}

	bool FrameView::TakeSwitchChanges(std::vector<const RE::NiAVObject*>& a_out)
	{
		a_out.clear();
		a_out.swap(frameSwitchChanges);
		return std::exchange(frameSwitchResync, false);
	}

	void FrameView::LeaveWorldCategories()
	{
		// Out of the world no cell is attached, but no world frame captures that. The last capture would keep the world's cells
		// tracked, since their detaches look like moves under category nodes still in the set, and its nodes would stay held.
		auto capture = std::make_shared<CategoryCapture>();
		capture->generation = ++categoryCaptures;
		SceneCoverage::SetCategories({});
		channels.categoryPosted.Post(std::make_unique<std::shared_ptr<const CategoryCapture>>(capture));
		WakeScenePass(SceneWake::Capture);
		// The held captures name the world's cell nodes. The engine lane lets go of them on the main thread.
		for (auto& held : categoryCapturesHeld)
			SceneRenderer::EngineReleases::PushOwner(std::move(held));
		categoryCapturesHeld.clear();
		categoryCapturesHeld.push_back(capture);
		categoryCapture = std::move(capture);
		loadSinceCapture = true;
	}

	void FrameView::CaptureCategories(bool a_force)
	{
		// The set changes only when a cell attaches or detaches. The signature is read again only after a watched edit or an input move.
		// The unheld roots come and go every few frames apart from it.
		DCLF_ZONE("CS.DCLF.Ingest.CaptureCategories");
		const auto start = std::chrono::steady_clock::now();
		const auto timed = [&] { categoryCaptureNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()); };
		SceneTracker::RetireCategoryNodes();
		// The coordinator let go of its copy before moving the generation, so these engine references are released here on the render thread.
		const std::uint64_t applied = channels.categoryAppliedGeneration.load(std::memory_order_acquire);
		while (categoryCapturesHeld.size() > 1 && categoryCapturesHeld.front()->generation < applied)
			categoryCapturesHeld.pop_front();
		// Otherwise every node under the captured cells would be held until the next cell change.
		const std::uint64_t pinsReleased = channels.categoryPinsReleased.load(std::memory_order_acquire);
		for (const auto& held : categoryCapturesHeld)
			if (held->generation <= pinsReleased && !held->pins.empty())
				std::exchange(held->pins, {});
		const std::uint64_t signature = RefreshCategorySignature(a_force);
		// Read before the gather. An edit made during it moves them again.
		const std::uint64_t unheldEdits = SceneTracker::UnheldEdits();
		const bool full = a_force || loadSinceCapture || !categoryCapture || signature != categoryCapture->signature;
		if (categoryCapture)
			CheckSceneCoverage(*categoryCapture);
		if (!full && unheldEdits == categoryWatch.unheldEdits)
			return timed();
		categoryWatch.unheldEdits = unheldEdits;
		UnheldRootsScope unheldScope;
		unheldScope.Enter();
		auto capture = std::make_shared<CategoryCapture>();
		capture->generation = ++categoryCaptures;
		capture->signature = signature;
		if (full) {
			++categoryCapturesMade;
			GatherCategoryNodes(*capture);
		} else {
			DeriveUnheldCapture(*categoryCapture, *capture);
		}
		capture->held.reserve(capture->nodes.size());
		for (auto* node : capture->nodes)
			if (!capture->unheld.contains(node))
				capture->held.emplace_back(node);
		PushCategoryRoots(*capture, categoryCapture.get(), categoryMirrorRecords, categoryMirrorCaptures);
		std::vector<const void*> keys(capture->nodes.begin(), capture->nodes.end());
		for (const auto& [root, entry] : capture->roots)
			keys.push_back(root);
		SceneCoverage::SetCategories(std::move(keys));
		// Posted latest-wins after the roots' pushes, so the pass that takes it, or one before it, drains them. A new category node's content comes from
		// the mirror and its references from the record pins the coordinator keeps (Coordinator::PinRecords).
		channels.categoryPosted.Post(std::make_unique<std::shared_ptr<const CategoryCapture>>(capture));
		WakeScenePass(SceneWake::Capture);
		categoryCapturesHeld.push_back(capture);
		categoryCapture = std::move(capture);
		loadSinceCapture = false;
		timed();
	}

	void FrameView::PostAccumulateInputs()
	{
		DCLF_ZONE("CS.DCLF.Accumulate.Inputs");
		PostAncestorMap();
	}

	void FrameView::PostAncestorMap()
	{
		// Light Limit Fix swaps its room map at its own point, so only a copy is posted.
		if (!Extensions::AncestorValueOn())
			return;
		const auto& value = *Extensions::AncestorValue();
		const std::uint64_t generation = value.generation();
		if (generation == ancestorMapPostedGeneration)
			return;
		auto map = std::make_shared<Extensions::AncestorValueMap>();
		Api::AncestorMapSink sink(*map);
		value.fill(sink);
		auto input = std::make_unique<AncestorMapInput>();
		input->map = std::move(map);
		input->generation = generation;
		channels.ancestorMapPosted.Post(std::move(input));
		ancestorMapPostedGeneration = generation;
		channels.accumulateInputs.ancestorMapsPosted.fetch_add(1, std::memory_order_relaxed);
	}

	void FrameView::PostPipelineFrame(const GeometryPort::PipelineFrame& a_frame)
	{
		channels.pipelineFramePosted.Post(std::make_unique<GeometryPort::PipelineFrame>(a_frame));
		channels.accumulateInputs.pipelineFramesPosted.fetch_add(1, std::memory_order_relaxed);
	}

	void FrameView::CaptureLightingShader()
	{
		// The engine's BSLightingShader instance (0x14338ca00). Read before the frame inputs' post, so the scene lane reads only what was set before it.
		if (EngineShaders::Lighting())
			return;
		static const REL::Relocation<RE::BSShader**> lightingShader{ REL::Offset(Engine::Address::kLightingShader) };
		if (auto* shader = *lightingShader.get(); shader && shader->shaderType.get() == RE::BSShader::Type::Lighting)
			EngineShaders::SetLighting(shader);
	}

	void FrameView::LatchAccumulator()
	{
		// CS's RenderWorld starts no accumulator: the main camera's is the main accumulator (StartAccumulating made it current).
		static REL::Relocation<RE::BSGraphics::BSShaderAccumulator**> mainAccumulator{ REL::Offset(Engine::Address::kMainAccumulator) };
		auto* accumulator = ::RenderGraph::Engine::Native::WorldPass::InRenderWorld() ? *mainAccumulator.get() :
		                                                                                *CS_ENGINE_READ(Accumulator, CapturePoint, globals::game::currentAccumulator).get();
		if (!accumulator || accumulator == latchedAccumulator)
			return;
		if (latchedAccumulator) {
			static bool logged = false;
			if (!logged) {
				logged = true;
				logger::warn("[DCLF] the main camera's accumulator changed ({} -> {}); the tables follow it",
					static_cast<const void*>(latchedAccumulator), static_cast<const void*>(accumulator));
			}
		}
		latchedAccumulator = accumulator;
	}
}
