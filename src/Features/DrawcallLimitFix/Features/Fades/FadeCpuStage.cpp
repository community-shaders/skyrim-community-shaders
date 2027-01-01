// FadeStateCS on the CPU, as the "fade-states-cpu" frame row set. The kick gathers the frame's inputs. The producer steps every root,
// reports milestones to the write-back and publishes the frame's CullFrame. It runs before the culls, so its states are the current
// frame's, where FadeStateCS's are one frame old.

#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Portals/DrawnView.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramsCpu.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Utils/Zones.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "Snapshot/ShadowCameras.h"

#include <Tracy/Tracy.hpp>
#include <Tracy/TracyC.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Features::Fades
{
	namespace
	{
		Api::FrameRowSetId cpuStatesPool;

		// The shaders skip a root row whose Object, the row's padding here, is this. The generation alone says which rows have a root.
		constexpr std::uint32_t kNoObject = ~0u;
		static_assert(FadeRootStatic{}.pad != kNoObject);

		/** @brief Holds no engine references. */
		struct CpuStageInput
		{
			std::shared_ptr<const Direct::ViewBatchSet> set;
			std::uint32_t sceneFrame = 0;
			std::uint32_t previousStamp = Direct::kNoPreviousStamp;
			std::uint64_t publication = 0;
			HeldRetirement<"fade stage's input (retirement)"> retirement;
			HeldTables<"fade stage's input"> tables;
			std::shared_ptr<const EntryRoots> entryRoots;
			std::shared_ptr<FadeScene> scene;
			FadeFrame frame{};
			ShadowCameras::Planes camera;  // no active planes when there is no camera
			std::array<float, 4> fadeEye{};
			std::array<float, 2> treeHeight{};
			LodFadeFrame lodFade{};
			DecalFadeFrame decalFade{};
			std::shared_ptr<const AnimatedBatch> animated;                   // the animation job's fade updates to step, or null
			std::shared_ptr<const std::vector<std::uint32_t>> rootPrograms;  // by root slot
			std::shared_ptr<const ::DCLF::Portals::DrawnWalk> portals;       // null: the frustum alone
			// Set on GPU-driven frames: the stage only reads and steps routedRoots, and FadeStateCS stays in charge.
			bool observer = false;
			// Made by the producer from set (RoutedRoots), off the render thread.
			mutable std::shared_ptr<const std::vector<std::uint32_t>> routedRoots;
		};

		// Render thread. Frames share the vector, so it is replaced, never edited.
		struct ProgramsMirror
		{
			std::shared_ptr<const std::vector<std::uint32_t>> programs = std::make_shared<std::vector<std::uint32_t>>();
			std::uint64_t key = 0, rootsEpoch = 0, inputVersion = 0;
			bool judged = false;
			std::vector<std::uint32_t> roots, asked, answers;  // kept to reuse the allocations
			std::vector<const void*> nodes;                    // asked's
		};
		ProgramsMirror programsMirror;
		std::shared_ptr<const CpuStageInput> idleInput = std::make_shared<CpuStageInput>();

		// Producer only, one at a time. reported holds each root's last reported generation and milestone.
		KeptWholeArray<FadeNodeState> cpuStates;
		std::vector<FadeNodeState> observerStates;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> reported;

		/** @brief Backing for a CullFrame's spans, recycled once no cull holds it. */
		struct FrameStorage
		{
			std::vector<std::array<float, 4>> sunEntry, fadeNode;
			std::vector<std::uint32_t> rootWords, rootGenerations, rootPrograms;
			std::shared_ptr<const ::DCLF::Portals::DrawnWalk> portals;
			std::vector<FadeNodeState> rootStates;
			FrameStorage* next = nullptr;
		};
		std::atomic<FrameStorage*> freeStorage{ nullptr };

		FrameStorage* takenStorage = nullptr;  // producer only: taken from freeStorage and not used yet

		/**
		 * @brief Producer only. Takes the whole free list at once: popping one entry would read its next pointer while another thread may take the
		 * entry and give it back.
		 */
		FrameStorage* TakeStorage()
		{
			if (!takenStorage)
				takenStorage = freeStorage.exchange(nullptr, std::memory_order_acquire);
			return takenStorage ? std::exchange(takenStorage, takenStorage->next) : new FrameStorage();
		}
		/** @brief Called by the last cull to release the storage. Any thread. */
		void GiveBackStorage(FrameStorage* a_storage)
		{
			a_storage->next = freeStorage.load(std::memory_order_relaxed);
			while (!freeStorage.compare_exchange_weak(a_storage->next, a_storage, std::memory_order_release, std::memory_order_relaxed)) {}
		}

		/** @brief Roots to judge again: of the first a_before those written since the last judging, and all after them. */
		void CollectRoots(const SceneTables& a_tables, std::size_t a_before, std::size_t a_count, std::vector<std::uint32_t>& a_roots)
		{
			a_roots.clear();
			if (const auto* family = a_before ? Draws::RootFamilyOf(a_tables) : nullptr)
				family->Journal().Take().ForEachRun(programsMirror.rootsEpoch, a_before, [&](std::uint64_t a_first, std::uint64_t a_runs) {
					for (std::uint64_t r = a_first; r < a_first + a_runs && r < a_before; ++r)
						a_roots.push_back(static_cast<std::uint32_t>(r));
				});
			for (std::size_t r = a_before; r < a_count; ++r)
				a_roots.push_back(static_cast<std::uint32_t>(r));
		}

		/** @brief Render thread. An observer steps the batch FadeStateCS's commit kept last frame, otherwise it is the ticket's. */
		void TakeAnimated(CpuStageInput& a_input)
		{
			auto observed = TakeObserverAnimatedBatch();
			a_input.animated = a_input.observer ? std::move(observed) : TakeAnimatedBatch();
			const AnimatedFadeInputs anim = a_input.animated ? a_input.animated->inputs : AnimatedFadeInputs{};
			std::copy_n(anim.eye, 3, a_input.frame.animEye);
			a_input.frame.animLodAdjust = anim.lodAdjust;
			a_input.frame.animCounter = anim.counter;
			a_input.frame.animDeltaTime = anim.deltaTime;
			if (!anim.valid)
				a_input.animated = nullptr;
		}

		/** @brief The sorted root slots the set's lanes name, kept for the set. */
		std::shared_ptr<const std::vector<std::uint32_t>> RoutedRoots(const std::shared_ptr<const Direct::ViewBatchSet>& a_set)
		{
			static std::weak_ptr<const Direct::ViewBatchSet> madeFor;
			static std::shared_ptr<const std::vector<std::uint32_t>> made;
			if (made && madeFor.lock() == a_set)
				return made;
			auto roots = std::make_shared<std::vector<std::uint32_t>>();
			for (const auto& list : a_set->lists)
				for (const auto& batch : list)
					for (std::uint32_t lane = 0; batch.fadeRoot && lane < batch.count; ++lane)
						if (batch.fadeRoot[lane])
							roots->push_back(batch.fadeRoot[lane] - 1);
			std::sort(roots->begin(), roots->end());
			roots->erase(std::unique(roots->begin(), roots->end()), roots->end());
			madeFor = a_set;
			made = std::move(roots);
			return made;
		}

		Api::FrameValueInput CpuStatesKick(const Api::FrameRowSetKick&)
		{
			DCLF_ZONE("CS.DCLF.FV.Kick.FadeCpuStates");
			TracyCZoneN(fadeArm, "CS.DCLF.FV.Kick.Fade.Arm", true);
			auto arm = Direct::TakeCpuFrameArm();
			const auto& view = Scene::FrameView::Get();
			auto tables = view.AcceptedTables();
			const auto* scene = IndirectDraws::Get().Scene();
			TracyCZoneEnd(fadeArm);
			if (!arm.set || !tables || !scene)
				return { idleInput };
			auto input = std::make_shared<CpuStageInput>();
			input->observer = arm.observer;
			input->set = std::move(arm.set);
			input->sceneFrame = arm.sceneFrame;
			if (!arm.observer)
				input->previousStamp = Direct::MainStampBefore(arm.sceneFrame);
			input->entryRoots = view.GetEntryRoots();
			input->publication = view.InstalledSequence();
			input->retirement = view.InstalledRetirement();
			input->scene = SharedSceneOf(*scene);
			// The inputs the depth commit samples for FadeStateCS.
			TracyCZoneN(fadeSample, "CS.DCLF.FV.Kick.Fade.SampleFrame", true);
			input->frame = FadeState::SampleFrame();
			TracyCZoneEnd(fadeSample);
			input->fadeEye = FadeState::FadeEye();
			input->treeHeight = FadeState::TreeHeightTest();
			input->lodFade = SampleLodFadeFrame();
			input->decalFade = SampleDecalFadeFrame();
			(void)::DCLF::Portals::DrawnPlanes(input->camera);
			TakeAnimated(*input);
			input->rootPrograms = JudgedRootPrograms(*tables);
			{
				DCLF_ZONE("CS.DCLF.FV.Kick.Fade.ProgramWords");
				input->portals = ::DCLF::Portals::DrawnPrograms();
			}
			input->tables = std::move(tables);
			Direct::OfferCullFrame(input->sceneFrame, input->set);
			return { std::move(input) };
		}

		// Producer only. animatedSlots are the counts to clear next time.
		std::vector<std::uint8_t> animatedCounts;
		std::vector<std::uint32_t> animatedSlots;

		/** @brief Animated updates by root slot. Leaves out roots the tables no longer list. */
		std::span<const std::uint8_t> CountAnimated(const CpuStageInput& a_input, const Api::RootListView& a_list)
		{
			for (const std::uint32_t slot : animatedSlots)
				animatedCounts[slot] = 0;
			animatedSlots.clear();
			if (animatedCounts.size() < a_list.rows.size())
				animatedCounts.resize(a_list.rows.size(), 0);
			const std::span<const AnimatedFadeRoot> batch = a_input.animated ? std::span<const AnimatedFadeRoot>(a_input.animated->roots) : std::span<const AnimatedFadeRoot>{};
			for (const auto& root : batch) {
				if (root.slot >= a_list.rows.size() || root.slot >= a_list.nodes.size() || a_list.nodes[root.slot] != root.node ||
					a_list.rows[root.slot].generation != root.generation)
					continue;
				auto& count = animatedCounts[root.slot];
				if (!count)
					animatedSlots.push_back(root.slot);
				count = static_cast<std::uint8_t>(std::min<std::uint32_t>(count + root.updates, kFadeAnimatedCountMask));
			}
			return std::span<const std::uint8_t>(animatedCounts.data(), a_list.rows.size());
		}

		/** @brief FadeStateCS's FadeMilestone. */
		std::uint32_t Milestone(const FadeNodeState& a_state)
		{
			const std::uint32_t fade = a_state.currentFade <= 0.0f ? 0u : (a_state.currentFade >= 1.0f ? 2u : 1u);
			return fade | ((a_state.levels & 0xFu) << 2) | (((a_state.levels >> 12) & 0x7u) << 6);
		}
		// Milestone never returns this, so the next milestone always differs.
		constexpr std::uint32_t kNoMilestone = ~0u;

		std::uint32_t ProgramCount(const CpuStageInput& a_input)
		{
			return a_input.portals ? a_input.portals->words[kPortalSetBytes / 4] : 0u;
		}

		bool CameraInView(const CpuStageInput& a_input, std::uint32_t a_bits, const float a_centre[3], float a_radius)
		{
			if (a_bits & kFadeRootAlwaysDraw)
				return true;
			const auto& planes = a_input.camera;
			for (std::uint32_t p = 0; p < 6; ++p) {
				if (!(planes.mask & (1u << p)))
					continue;
				const auto& n = planes.plane[p];
				if (n[0] * a_centre[0] + n[1] * a_centre[1] + n[2] * a_centre[2] - n[3] < -a_radius)
					return false;
			}
			return true;
		}

		/** @brief The GPU fade query's choice between the frustum test and the portal program. */
		bool RootInView(const CpuStageInput& a_input, std::uint32_t a_program, const FadeRootStatic& a_root, const float a_centre[3], float a_radius)
		{
			// The world map hides it: the main view doesn't visit it, and its fade stands still.
			if (((a_root.bits >> kFadeRootMapHiddenShift) & a_input.frame.mapHides) != 0u)
				return false;
			// The planes are absolute, so a margin keeps rounding from culling. A zero radius stays zero, for the portal test to cull.
			const float margin = ::SceneRenderer::Draws::CullPlaneMargin(a_input.fadeEye[0], a_input.fadeEye[1], a_input.fadeEye[2]);
			const float radius = a_radius > 0.0f ? a_radius + margin : a_radius;
			if (a_program >= ProgramCount(a_input) || (a_root.bits & kFadeRootPreprocessed))
				return CameraInView(a_input, a_root.bits, a_centre, radius);
			const std::uint32_t flags = ((a_root.bits & kFadeRootAlwaysDraw) ? ::DCLF::Portals::kPortalNodeAlwaysDraw : 0u) |
			                            ((a_root.bits & kFadeRootPreprocessHidden) ? ::DCLF::Portals::kPortalNodeNotVisible : 0u);
			return ::DCLF::Portals::PortalTestCpu(a_input.portals->words, a_program, a_centre, radius, flags) == 1;
		}

		/** @brief What the culls read for the root's members. */
		std::uint32_t RootWordOf(const FadeNodeState& a_effective, const FadeNodeState& a_state, const FadeRootStatic& a_row, std::uint32_t a_sceneFrame)
		{
			std::uint32_t word = Direct::kRootListed;
			if (a_effective.currentFade < 1.0f)
				word |= Direct::kRootFading;
			// An unsettled root recurses only while its fade is above 0 and its fadeAmount is not 0.
			const bool settledIn = (a_effective.flags & kFadeFlagSettled) && a_row.fadeAmount == 1.0f && a_effective.currentFade == 1.0f;
			if (!settledIn && (!(a_effective.currentFade > 0.0f) || a_row.fadeAmount == 0.0f))
				word |= Direct::kRootFadedOutOfOcclusion;
			if (a_state.generation == a_row.generation) {
				word |= (a_state.verdict & kFadeVerdictServiced) ? Direct::kRootServiced : 0u;
				word |= (a_state.verdict & kFadeVerdictDrawn) ? Direct::kRootDrawn : 0u;
				word |= (a_state.verdict & kFadeVerdictInView) ? Direct::kRootInView : 0u;
				word |= a_state.frame == a_sceneFrame ? Direct::kRootUpdated : 0u;
			}
			// A root no update has decided on: its seed's verdict, or nothing drawn at fade or fadeAmount 0. As BuildDrawsCS's RootDecides.
			if (!(word & Direct::kRootServiced)) {
				const bool takesAmount = (a_row.bits & kFadeRootPlanMask) != kFadeRootOther && ((a_effective.levels >> 8) & 0xFu) != 6u;
				if (a_effective.verdict & kFadeVerdictServiced)
					word |= Direct::kRootServiced | ((a_effective.verdict & kFadeVerdictDrawn) ? Direct::kRootDrawn : 0u);
				else if ((a_effective.frame == 0 && !(a_effective.currentFade > 0.0f)) || (takesAmount && a_row.fadeAmount == 0.0f))
					word |= Direct::kRootServiced;
			}
			const std::uint32_t level = std::min(a_effective.levels & 0xFu, 3u);
			word |= level << Direct::kRootLodShift;
			if (((a_effective.levels >> 8) & kFadeTransitionMask) != kFadeTransitionSettled && level < 3 && static_cast<int>(a_effective.blend * 31.0f) > 0)
				word |= Direct::kRootLodCopy;
			return word;
		}

		/** @brief events and marked belong to the chunk alone. */
		struct StepContext
		{
			const CpuStageInput& input;
			const Api::RootListView& list;
			const std::vector<FadeRootStatic>& seeds;
			const std::vector<FadeRootBound>& bounds;
			FrameStorage& storage;
			std::vector<FadeNodeState>& states;
			std::vector<FadeEvent>& events;
			std::vector<std::uint32_t>& marked;  // cpuStates.Mark is not thread-safe, so marks are applied after the chunks
			std::span<const std::uint8_t> animated;
		};

		/** @brief FadeStateCS's ReportMilestone. */
		void Report(StepContext& a_context, std::uint32_t a_root, const FadeRootStatic& a_row, const FadeNodeState& a_state)
		{
			auto& last = reported[a_root];
			// A new listing always writes its first update, since the engine may have stepped the node after the seed was read.
			if (last.first != a_row.generation)
				last = { a_row.generation, kNoMilestone };
			const std::uint32_t milestone = Milestone(a_state);
			if (last.second != milestone)
				a_context.events.push_back({ .root = a_root,
					.generation = a_row.generation,
					.flags = a_state.flags,
					.currentFade = a_state.currentFade,
					.levels = a_state.levels,
					.blend = a_state.blend,
					.amountFade = a_state.amountFade });
			last.second = milestone;
		}

		/** @brief FadeStateCS's main for one root slot. */
		void StepRoot(StepContext& a_context, std::uint32_t a_slot)
		{
			const auto& input = a_context.input;
			const FadeRootStatic& row = a_context.list.rows[a_slot];
			FadeNodeState& state = a_context.states[a_slot];
			auto& storage = a_context.storage;
			storage.rootGenerations[a_slot] = row.generation;
			const bool listed = row.generation != 0;
			FadeRootStatic root = row;
			const bool merged = listed && MergeFadeSeed(row, a_context.seeds.data(), a_context.seeds.size(), a_slot, root);
			// A root waits for its first sampled bound like its seed.
			const FadeRootBound* bound = merged && a_slot < a_context.bounds.size() && a_context.bounds[a_slot].generation == root.generation ? &a_context.bounds[a_slot] : nullptr;
			if (merged) {
				if (state.generation != root.generation) {
					state = root.initial;
					state.generation = root.generation;
					state.verdict = 0;
					state.frame = 0;
				}
				if (root.bits & kFadeRootTyped)
					state.levels = (state.levels & ~0xF00u) | (((root.bits & kFadeRootTypeMask) >> kFadeRootTypeShift) << 8);
				if (state.frame != input.sceneFrame && input.frame.lodAdjust != 0.0f && bound) {
					const float* centre = bound->centre;
					const float radius = bound->radius;
					state.verdict = 0;
					const std::uint32_t updates = a_slot < a_context.animated.size() ? a_context.animated[a_slot] : 0u;
					if (updates)
						FadeState::AnimatedUpdate(state, root, centre, input.frame, updates);
					const std::uint32_t program = a_slot < input.rootPrograms->size() ? (*input.rootPrograms)[a_slot] : kPortalNoProgram;
					if (RootInView(input, program, root, centre, radius))
						state.verdict = FadeState::OnVisible(state, root, centre, input.frame);
					if (updates)
						state.verdict |= kFadeVerdictAnimated | (updates << 5);
					state.frame = input.sceneFrame;
					if (!input.observer) {
						a_context.marked.push_back(a_slot);
						Report(a_context, a_slot, root, state);
					}
				}
			}
			// As BuildDrawsCS's RootState: the root's own state, then its seed's, then its row's.
			const FadeNodeState effective = state.generation == row.generation ? state : (merged ? root.initial : UnseededFadeState(row));
			if (!input.observer)
				storage.rootStates[a_slot] = effective;
			storage.rootWords[a_slot] = listed ? RootWordOf(effective, state, row, input.sceneFrame) : 0u;
		}

		/** @brief The next producer rewrites the source while culls read the copy. */
		void CopyRows(std::span<const BindlessPlacement> a_rows, FrameStorage& a_storage)
		{
			a_storage.sunEntry.resize(a_rows.size());
			a_storage.fadeNode.resize(a_rows.size());
			for (std::size_t o = 0; o < a_rows.size(); ++o) {
				std::memcpy(a_storage.sunEntry[o].data(), a_rows[o].sunEntry, sizeof(float) * 4);
				std::memcpy(a_storage.fadeNode[o].data(), a_rows[o].lodFadeNode, sizeof(float) * 4);
			}
		}

		/** @brief The CullFrame owns a_storage and gives it back when the last cull lets go. */
		std::shared_ptr<Direct::CullFrame> MakeCullFrame(const CpuStageInput& a_input, std::uint64_t a_seq, FrameStorage* a_storage)
		{
			auto frame = std::make_shared<Direct::CullFrame>();
			auto& s = *a_storage;
			frame->sceneFrame = a_input.sceneFrame;
			frame->stamp = a_input.sceneFrame & 0x0FFFFFFFu;
			frame->previousStamp = a_input.previousStamp;
			frame->frameValuesSeq = a_seq;
			frame->set = a_input.set;
			frame->sunEntry = s.sunEntry;
			frame->fadeNode = s.fadeNode;
			frame->rootWords = s.rootWords;
			frame->rootStates = s.rootStates;
			frame->rootGenerations = s.rootGenerations;
			frame->rootPrograms = s.rootPrograms;
			if (s.portals)
				frame->programs = s.portals->words;
			// Portal tests only decide visibility stamps, and an observer's culls stamp nothing.
			frame->reportsVisibility = !a_input.observer;
			if (!a_input.observer)
				frame->portalTestBatch = &::DCLF::Portals::PortalTestCpuBatch;
			frame->fadeEye = a_input.fadeEye;
			frame->treeHeight = a_input.treeHeight;
			frame->lodFade = a_input.lodFade;
			frame->decalFade = a_input.decalFade;
			frame->tables = a_input.tables;
			frame->retirement = a_input.retirement;
			frame->entryRoots = a_input.entryRoots;
			frame->storage = std::shared_ptr<const void>(a_storage, [](const void* a_owned) { GiveBackStorage(static_cast<FrameStorage*>(const_cast<void*>(a_owned))); });
			return frame;
		}

		void CpuStatesSample(Api::FrameRowSetProducer& a_producer)
		{
			const auto* input = a_producer.Input<CpuStageInput>();
			if (!input || !input->set || !input->tables) {
				// Nothing draws from the last frame any more.
				if (!Draws::CpuFrame())
					Direct::DropCullFrame();
				return;
			}
			DCLF_ZONE("CS.DCLF.FadeCpuStage");
			TracyCZoneN(fPrep, "CS.DCLF.FadeCpuStage.Prepare", true);
			const bool observer = input->observer;
			if (!observer)
				a_producer.BeginBuild(cpuStates);
			const auto list = Extensions::RootListOf(*input->tables);
			const std::size_t roots = list.rows.size();
			auto& states = observer ? observerStates : cpuStates.Mutable();
			if (states.size() < roots) {
				const std::size_t first = states.size();
				states.resize(roots, FadeNodeState{});
				if (!observer)
					cpuStates.MarkRange(first, roots - first);
			}
			if (reported.size() < roots)
				reported.resize(roots, { 0u, 0u });
			auto* storage = TakeStorage();
			const auto rows = Direct::SampledRows(a_producer.seq);
			storage->rootWords.assign(roots, 0u);
			// 0 for a root the stage does not step, which has no answer.
			storage->rootGenerations.assign(roots, 0u);
			if (observer) {
				storage->sunEntry.clear();
				storage->fadeNode.clear();
				storage->rootStates.clear();
				storage->rootPrograms.clear();
				storage->portals.reset();
			} else {
				{
					DCLF_ZONE("CS.DCLF.FadeCpuStage.CopyRows");
					ZoneValue(rows.size());
					CopyRows(rows, *storage);
				}
				storage->rootStates.assign(roots, FadeNodeState{});
				// A program past the frame's count falls back to the frustum test.
				const std::uint32_t count = ProgramCount(*input);
				storage->rootPrograms.assign(roots, kPortalNoProgram);
				for (std::size_t r = 0; r < roots && r < input->rootPrograms->size(); ++r)
					if ((*input->rootPrograms)[r] < count)
						storage->rootPrograms[r] = (*input->rootPrograms)[r];
				storage->portals = input->portals;
			}
			// Every root, or an observer's routed roots that are still listed.
			if (observer && !input->routedRoots) {
				DCLF_ZONE("CS.DCLF.FadeCpuStage.RoutedRoots");
				input->routedRoots = RoutedRoots(input->set);
			}
			const std::uint32_t* routed = observer ? input->routedRoots->data() : nullptr;
			const std::size_t steps = observer ? static_cast<std::size_t>(std::lower_bound(input->routedRoots->begin(), input->routedRoots->end(), roots) - input->routedRoots->begin()) : roots;
			const auto slotAt = [&](std::size_t a_step) { return routed ? routed[a_step] : static_cast<std::uint32_t>(a_step); };
			// A step touches only its own slot. Events and marks are kept per chunk and merged in root order.
			constexpr std::size_t kRootGrain = 256;
			const std::size_t chunks = (steps + kRootGrain - 1) / kRootGrain;
			std::vector<std::vector<FadeEvent>> chunkEvents(chunks);
			std::vector<std::vector<std::uint32_t>> chunkMarked(chunks);
			const auto& seeds = ProducerSeeds();
			const auto& bounds = ProducerRootBounds();
			const auto animated = CountAnimated(*input, list);
			TracyCZoneValue(fPrep, steps);
			TracyCZoneEnd(fPrep);
			TracyCZoneN(fSteps, "CS.DCLF.FadeCpuStage.Steps", true);
			::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.FadeCpuStage.Roots", steps, kRootGrain, [&](std::size_t a_begin, std::size_t a_end) {
				const std::size_t chunk = a_begin / kRootGrain;
				StepContext context{ *input, list, seeds, bounds, *storage, states, chunkEvents[chunk], chunkMarked[chunk], animated };
				for (std::size_t r = a_begin; r < a_end; ++r)
					StepRoot(context, slotAt(r));
			});
			TracyCZoneEnd(fSteps);
			DCLF_ZONE_NAMED(fTail, "CS.DCLF.FadeCpuStage.Publish", true);
			if (!observer) {
				std::vector<FadeEvent> events;
				for (std::size_t c = 0; c < chunks; ++c) {
					events.insert(events.end(), chunkEvents[c].begin(), chunkEvents[c].end());
					for (const std::uint32_t slot : chunkMarked[c])
						cpuStates.Mark(slot);
				}
				if (input->scene && input->scene->fadeWriteBack)
					input->scene->fadeWriteBack->Post(input->sceneFrame, std::move(events), { input->tables, input->publication, input->retirement });
			}
			Direct::PublishCullFrame(MakeCullFrame(*input, a_producer.seq, storage));
		}

		void CpuStatesSend(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.Send(cpuStates);
		}
	}

	std::shared_ptr<const std::vector<std::uint32_t>> JudgedRootPrograms(const SceneTables& a_tables)
	{
		auto& m = programsMirror;
		auto& portals = PortalViews::Get();
		const auto list = Extensions::RootListOf(a_tables);
		const std::uint64_t inputVersion = portals.ProgramsVersion();
		const std::uint64_t key = list.contentEpoch * 0x9E3779B97F4A7C15ull ^ inputVersion;
		if (m.judged && m.key == key)
			return m.programs;
		DCLF_ZONE("CS.DCLF.Fade.JudgeRoots");
		const std::size_t count = list.nodes.size();
		auto programs = std::make_shared<std::vector<std::uint32_t>>(*m.programs);
		if (!m.judged || m.inputVersion != inputVersion || programs->size() > count)
			programs->clear();
		CollectRoots(a_tables, programs->size(), count, m.roots);
		m.asked.clear();
		m.nodes.clear();
		programs->resize(count, kPortalNoProgram);
		for (const std::uint32_t root : m.roots) {
			(*programs)[root] = kPortalNoProgram;
			if (const void* node = list.nodes[root]) {
				m.asked.push_back(root);
				m.nodes.push_back(node);
			}
		}
		m.answers.resize(m.asked.size());
		portals.ProgramsOf(m.nodes, m.answers);
		for (std::size_t k = 0; k < m.asked.size(); ++k)
			(*programs)[m.asked[k]] = m.answers[k];
		if (m.roots.size() == count && Portals::History::RootsWanted())
			Portals::History::NoteRoots(m.nodes, m.answers);
		m.programs = std::move(programs);
		m.key = key;
		m.rootsEpoch = list.contentEpoch;
		m.inputVersion = inputVersion;
		m.judged = true;
		return m.programs;
	}

	void RegisterCpuStage(Api::InstallContext& a_context)
	{
		// After the seeds and bounds, which its sample reads. Per render, since it steps the render's view batches.
		cpuStatesPool = a_context.RegisterFrameRowSet({ .name = "fade-states-cpu", .stride = sizeof(FadeNodeState), .perRender = true, .startsCulls = true, .kick = &CpuStatesKick, .sample = &CpuStatesSample, .send = &CpuStatesSend, .require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return Extensions::RootListOf(a_requirements.tables).Size(); } });
	}

	std::uint32_t CpuStatesIndex()
	{
		return FrameValues::Get().RowSetIndex(cpuStatesPool);
	}
}
