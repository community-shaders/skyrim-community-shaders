#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeNodeFields.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeRoots.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"  // WriteFadeStores
#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesAddresses.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesInternal.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "Snapshot/Holders.h"
#include "Utils/Zones.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Simulation/Lane/Lane.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <memory>
#include <utility>

namespace DCLF::Features::Fades
{
	namespace
	{
		using namespace Engine;

		// Same on SE and AE.
		constexpr SceneRenderer::Engine::Offset kAnimatedFadeCallSite{ { 19384, 0xe4 }, { 18972, 0xe4 } };  // AE 19384 (UpdateAnimationJob) -> AE 105486
		constexpr SceneRenderer::Engine::Offset kNodeOnVisible{ { 70307 }, { 68956 } };                     // NiNode::OnVisible
		constexpr std::size_t kNodeBoundZ = 0xEC;                                                           // NiAVObject::worldBound.center.z
		constexpr std::size_t kProcessCameraUpdates = 0x11C;                                                // byte: NiCullingProcess::cameraRelatedUpdates

		// The animation job's fade updates. All calls of one animation update have the same inputs: the first caller publishes them. Only the
		// game half drains the queue (TakeAnimatedPart), after the update's jobs. A late update of the list jobs goes to the next ticket.
		RenderGraph::Frame::EventQueue<AnimatedFadeRoot> animatedNodes;
		enum : std::uint32_t
		{
			kAnimatedEmpty,
			kAnimatedWriting,
			kAnimatedPublished
		};
		std::atomic<std::uint32_t> animatedState{ kAnimatedEmpty };
		AnimatedFadeInputs animatedInputs{};          // written by the claimer only, read once published
		std::uint64_t batchSerial = 0;                // game thread
		std::atomic<std::uint64_t> takenSerial{ 0 };  // render side: the newest batch a render took
		// Published at Main::Update's entry. The main pass's readers end before the next entry. The overlapped lane's tail (lists 5-7 on job
		// threads) runs across it, so tables replaced meanwhile are kept until the tail is joined (retiredTables).
		std::atomic<const void*> fadeWriterTables{ nullptr };
		std::shared_ptr<const void> fadeWriterTablesHeld;  // main thread
		/** @brief Freed once Simulation::Lane::TailJoins() moves past joins. */
		struct RetiredTables
		{
			std::shared_ptr<const void> tables;
			std::uint64_t joins = 0;
		};
		std::vector<RetiredTables> retiredTables;  // main thread

		/** @brief Null before the family's first write. */
		const Scene::FadeRootTables* RootsOf(const void* a_tables)
		{
			return static_cast<const SceneTables*>(a_tables)->families.Columns<Scene::FadeRootTables>(Scene::FadeRootFamilyId());
		}

		/** @brief The published tables' roots, or null. */
		const Scene::FadeRootTables* WriterRoots()
		{
			const auto* tables = fadeWriterTables.load(std::memory_order_acquire);
			return tables ? RootsOf(tables) : nullptr;
		}

		/** @brief Main thread, at Main::Update's entry. Tails start later in the update, with the new tables. */
		void PublishWriterTables()
		{
			std::shared_ptr<const void> tables = Scene::FrameView::Get().AcceptedTables();
			fadeWriterTables.store(tables.get(), std::memory_order_release);
			const bool tail = Simulation::Lane::TailOutstanding();
			const std::uint64_t joins = Simulation::Lane::TailJoins();
			// The tail that ran when an entry was retired is joined once the count moved, or once no tail runs.
			std::erase_if(retiredTables, [&](const RetiredTables& a_retired) { return !tail || a_retired.joins != joins; });
			// Only a running tail can still hold the old tables.
			if (tail && fadeWriterTablesHeld && fadeWriterTablesHeld != tables)
				retiredTables.push_back({ std::move(fadeWriterTablesHeld), joins });
			fadeWriterTablesHeld = std::move(tables);
		}

		/** @brief Returns whether DCLF writes the root. */
		bool NoteAnimatedFade(const void* a_node, const float* a_camera)
		{
			// An unlisted node is the engine's. If it is listed later, its seed has this update.
			bool written = false;
			if (const auto* roots = WriterRoots()) {
				if (const auto it = roots->fadeRootIndex.find(a_node); it != roots->fadeRootIndex.end() && it->second < roots->fadeRoots.size()) {
					written = true;
					animatedNodes.Push({ a_node, it->second, roots->fadeRoots[it->second].generation });
				}
			}
			// a_camera is the world root camera's position and lodAdjust.
			if (!a_camera)
				return written;
			std::uint32_t state = animatedState.load(std::memory_order_acquire);
			if (state == kAnimatedEmpty && animatedState.compare_exchange_strong(state, kAnimatedWriting, std::memory_order_acquire)) {
				animatedInputs = { { a_camera[0], a_camera[1], a_camera[2] }, a_camera[3], Global<std::int32_t>(Address::kFadeFrameCounter), Global<float>(Address::kFadeStepTime), 1u };
				animatedState.store(kAnimatedPublished, std::memory_order_release);
			}
			return written;
		}

		/** @brief AE 19384's call of AE 105486: the animation job updates the fade of animated nodes the cull did not reach. FadeStateCS repeats it. */
		struct AnimatedFade
		{
			static void thunk(void* a_node, float a_amount, const float* a_camera)
			{
				if (!NoteAnimatedFade(a_node, a_camera))
					func(a_node, a_amount, a_camera);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief Whether BSFadeNode::OnVisible (AE 105485) goes on into a_node's children, by the fields the write-back left. a_cameraUpdates is the
		 * process's cameraRelatedUpdates.
		 */
		bool ShowsChildren(const void* a_node, bool a_cameraUpdates)
		{
			const float one = Global<float>(Address::kFloatOne);
			const float amount = At<float>(a_node, FadeNodeField::kFadeAmount), current = At<float>(a_node, FadeNodeField::kCurrentFade);
			const bool settled = (At<std::uint32_t>(a_node, kObjectFlags) & kFlagFadeSettled) && amount == one && current == one;
			if (!Global<std::uint8_t>(Engine::Address::kFadesOn) || settled)
				return true;
			if (a_cameraUpdates && (At<std::uint8_t>(a_node, FadeNodeField::kLodType) & 0xF) == 6 &&
				!(Global<float>(Engine::Address::kFadeSpecialA) != Global<float>(Engine::Address::kFadeSpecialB)))
				return true;
			return !(current <= 0.0f || amount == 0.0f);
		}

		/** @brief BSFadeNode::OnVisible (AE 105485) with the same control flow but none of its stores. */
		void WrittenFadeOnVisible(void* a_node, RE::NiCullingProcess* a_process, std::int32_t a_arg)
		{
			using NodeOnVisible = void (*)(void*, RE::NiCullingProcess*, std::int32_t);
			static const auto children = reinterpret_cast<NodeOnVisible>(REL::Module::get().base() + kNodeOnVisible);
			if (ShowsChildren(a_node, At<std::uint8_t>(a_process, kProcessCameraUpdates) != 0))
				children(a_node, a_process, a_arg);
		}

		enum class VisibleNode
		{
			Fade,
			Leaf,  // BSLeafAnimNode's (AE 105588): skips the leaf LOD step and the +0x13C store
			Tree   // BSTreeNode's (AE 105604): keeps the height test and skips the LOD stores at +0x153 and +0x14C
		};
		/** @brief One hook per a_kind, each with its own original. */
		template <VisibleNode a_kind>
		struct NodeOnVisible
		{
			static void thunk(void* a_node, RE::NiCullingProcess* a_process, std::int32_t a_arg)
			{
				if (!FadeWrittenByDclf(a_node)) {
					func(a_node, a_process, a_arg);
					return;
				}
				if constexpr (a_kind == VisibleNode::Tree)
					if (At<std::uint8_t>(a_process, Address::kProcessTreeHeightTest) && Global<std::uint8_t>(Address::kTreeHeightTestOn) &&
						At<float>(a_node, kNodeBoundZ) - Global<float>(Address::kTreeHeightBase) > Global<float>(Address::kTreeHeightLimit))
						return;
				WrittenFadeOnVisible(a_node, a_process, a_arg);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		using FadeOnVisible = NodeOnVisible<VisibleNode::Fade>;
		using LeafOnVisible = NodeOnVisible<VisibleNode::Leaf>;
		using TreeOnVisible = NodeOnVisible<VisibleNode::Tree>;

		/**
		 * @brief BSPSysLODModifier::Update scales emission and sizes by the fade node's LOD metric, which the engine's cull writes. DCLF writes the node
		 * only at a fade's events, so the metric is brought up to date here. Job threads.
		 */
		struct ParticleLod
		{
			static bool thunk(RE::NiPSysModifier* a_modifier, float a_time, RE::NiPSysData* a_data, RE::NiPoint3* a_positions, RE::NiPoint3* a_radii, RE::NiColorA* a_rotations)
			{
				if (const RE::NiParticles* system = a_modifier->target) {
					const auto* property = system->GetGeometryRuntimeData().shaderProperty.get();
					// Several systems under one node may store at once, nearly the same value.
					if (auto* node = property ? Lifetime::FadeNodeOf(*system, property) : nullptr; node && !(FlagsOf(node) & kFlagFadeSettled))
						std::atomic_ref<float>(At<float>(node, FadeNodeField::kLodMetric)).store(FadeState::MetricNow(*node), std::memory_order_relaxed);
				}
				return func(a_modifier, a_time, a_data, a_positions, a_radii, a_rotations);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief All or none, or a root would have two writers. */
		void InstallWriterHooks()
		{
			const auto base = REL::Module::get().base();
			stl::write_thunk_call<AnimatedFade>(base + kAnimatedFadeCallSite);
			// Detours also run for subclasses and for calls a plugin's own hook passes on.
			stl::detour_thunk<FadeOnVisible>(base + Address::kFadeOnVisible);
			stl::detour_thunk<LeafOnVisible>(base + Address::kLeafOnVisible);
			stl::detour_thunk<TreeOnVisible>(base + Engine::Address::kTreeOnVisible);
			constexpr std::size_t kModifierUpdate = 0x25;
			stl::write_vfunc<kModifierUpdate, ParticleLod>(RE::VTABLE_BSPSysLODModifier[0]);
			HookSites::NoteDetour("BSFadeNode::OnVisible's detour", FadeOnVisible::func.address());
			HookSites::NoteDetour("BSLeafAnimNode::OnVisible's detour", LeafOnVisible::func.address());
			HookSites::NoteDetour("BSTreeNode::OnVisible's detour", TreeOnVisible::func.address());
		}
	}

	void PreflightWriters()
	{
		const auto base = REL::Module::get().base();
		// Each hook calls on for other roots, so another plugin's hook is skipped only for these.
		constexpr std::string_view kWritten = "for roots DCLF writes";
		HookSites::RequireSkippingCall("the animation job's fade update", base + kAnimatedFadeCallSite, kWritten, base + Engine::Address::kFadeUpdate);
		const bool known = Address::kFadeOnVisible.Known() && Address::kLeafOnVisible.Known() && Engine::Address::kTreeOnVisible.Known();
		HookSites::RequireKnown("the fade OnVisibles", known);
		if (known) {
			HookSites::RequireSkippingEntry("BSFadeNode::OnVisible", base + Address::kFadeOnVisible, kWritten);
			HookSites::RequireSkippingEntry("BSLeafAnimNode::OnVisible", base + Address::kLeafOnVisible, kWritten);
			HookSites::RequireSkippingEntry("BSTreeNode::OnVisible", base + Engine::Address::kTreeOnVisible, kWritten);
		}
	}

	void WriteFadeWriters()
	{
		// First, so the engine's writers skip the roots the write-back covers.
		PublishWriterTables();
		ForgetUnlistedStoredFades();
		WriteFadeStores();
	}

	bool FadeWrittenByDclf(const void* a_node)
	{
		const auto* roots = WriterRoots();
		return roots && roots->fadeRootIndex.contains(a_node);
	}

	std::uint32_t WrittenFadeGeneration(const void* a_node)
	{
		const auto* roots = WriterRoots();
		if (!roots)
			return 0;
		const auto it = roots->fadeRootIndex.find(a_node);
		return it != roots->fadeRootIndex.end() && it->second < roots->fadeRoots.size() ? roots->fadeRoots[it->second].generation : 0;
	}

	bool WrittenFadeHides(const RE::NiAVObject& a_node)
	{
		return FadeState::PlanOf(a_node) != kFadeRootOther && !ShowsChildren(&a_node, true) && FadeWrittenByDclf(&a_node);
	}

	namespace
	{
		std::shared_ptr<const AnimatedBatch> observerBatch;  // render side
		std::vector<std::uint32_t> stampScratch;             // render side, per slot, zero between counts

		/** @brief Game half. The animation jobs ran before the frame start, so their updates are complete. */
		void DrainAnimatedFades(AnimatedBatch& a_batch)
		{
			animatedNodes.Drain([&](AnimatedFadeRoot&& a_root) { a_batch.roots.push_back(a_root); });
			if (animatedState.load(std::memory_order_acquire) == kAnimatedPublished)
				a_batch.inputs = animatedInputs;
			animatedState.store(kAnimatedEmpty, std::memory_order_release);
		}

		/** @brief Null when nothing was queued. */
		std::shared_ptr<const void> TakeAnimatedPart()
		{
			auto batch = std::make_shared<AnimatedBatch>();
			DrainAnimatedFades(*batch);
			if (batch->roots.empty() && !batch->inputs.valid)
				return nullptr;
			batch->serial = ++batchSerial;
			return batch;
		}

		/**
		 * @brief A ticket no render took hands its updates to the next one. The older batch's inputs stand for all, and each root is kept once with
		 * its count, so a long render stall can't grow the batch past the roots that animated.
		 */
		std::shared_ptr<const void> FoldAnimatedParts(const std::shared_ptr<const void>& a_older, const std::shared_ptr<const void>& a_fresh)
		{
			if (!a_older)
				return a_fresh;
			const auto& older = *static_cast<const AnimatedBatch*>(a_older.get());
			auto folded = std::make_shared<AnimatedBatch>(older);
			if (a_fresh) {
				const auto& fresh = *static_cast<const AnimatedBatch*>(a_fresh.get());
				std::vector<AnimatedFadeRoot> roots;
				roots.reserve(older.roots.size() + fresh.roots.size());
				ankerl::unordered_dense::map<const void*, std::size_t> index;
				index.reserve(roots.capacity());
				const auto add = [&](const AnimatedFadeRoot& a_root) {
					const auto [it, inserted] = index.try_emplace(a_root.node, roots.size());
					if (inserted) {
						roots.push_back(a_root);
						return;
					}
					auto& at = roots[it->second];
					if (at.slot == a_root.slot && at.generation == a_root.generation)
						at.updates += a_root.updates;
					else
						at = a_root;  // the node now has another row: only the newer one can match the tables
				};
				for (const auto& root : older.roots)
					add(root);
				for (const auto& root : fresh.roots)
					add(root);
				folded->roots = std::move(roots);
				if (!folded->inputs.valid)
					folded->inputs = fresh.inputs;
			}
			folded->serial = ++batchSerial;
			return folded;
		}
	}

	std::shared_ptr<const AnimatedBatch> TakeAnimatedBatch()
	{
		auto part = TicketPartHeld(TicketPart::AnimatedFades);
		if (!part)
			return nullptr;
		auto batch = std::static_pointer_cast<const AnimatedBatch>(std::move(part));
		// A repeat renders the same ticket, whose updates were stepped already.
		if (batch->serial <= takenSerial.load(std::memory_order_relaxed))
			return nullptr;
		takenSerial.store(batch->serial, std::memory_order_relaxed);
		return batch;
	}

	void KeepAnimatedBatchForObserver(std::shared_ptr<const AnimatedBatch> a_batch)
	{
		observerBatch = std::move(a_batch);
	}

	std::shared_ptr<const AnimatedBatch> TakeObserverAnimatedBatch()
	{
		return std::exchange(observerBatch, nullptr);
	}

	void CountAnimatedRoots(std::span<const AnimatedFadeRoot> a_roots, AnimatedStamps& a_stamps)
	{
		DCLF_ZONE("CS.DCLF.Fade.CountRoots");
		a_stamps.slots.clear();
		a_stamps.counts.clear();
		const auto tables = Extensions::RootListOf(Scene::FrameView::Get().GetTables());
		const std::size_t slots = std::min(tables.rows.size(), tables.nodes.size());
		if (stampScratch.size() < slots)
			stampScratch.resize(slots, 0u);
		// A batch can hold many roots, so the loop reads through plain pointers.
		const auto* nodes = tables.nodes.data();
		const auto* rows = tables.rows.data();
		auto* counts = stampScratch.data();
		for (const auto& root : a_roots) {
			if (root.slot >= slots || nodes[root.slot] != root.node || rows[root.slot].generation != root.generation)
				continue;
			if (counts[root.slot] == 0)
				a_stamps.slots.push_back(root.slot);
			counts[root.slot] += root.updates;
		}
		std::sort(a_stamps.slots.begin(), a_stamps.slots.end());
		a_stamps.counts.reserve(a_stamps.slots.size());
		for (const std::uint32_t slot : a_stamps.slots) {
			a_stamps.counts.push_back(counts[slot]);
			counts[slot] = 0;
		}
	}

	float FadeDistanceOf(const SceneCapture::NodeRecord& a_root)
	{
		const auto& g = FrameGlobals::Current();
		// AE 105506 returns 1.
		if (!g.fadesOn || !g.fadeLodUpdates)
			return 0.0f;
		const std::uint32_t type = a_root.fadeType;
		// Type 8 fades even out of view, and the type-6 branch never fades out. The engine draws both once they come into view.
		if (type == 8 || (type == 6 && g.fadeSpecialA == g.fadeSpecialB))
			return 0.0f;
		const float mult = g.fadeDistanceMult;
		const float nearDistance = mult * a_root.fadeNear;
		const float farDistance = mult * a_root.fadeFar;
		if (!(farDistance > nearDistance))
			return 0.0f;  // the fade value never falls below 1
		// The fade value is 1 - (x - near) / (far - near), with x the scaled distance. It reaches the threshold at x = limit.
		const float limit = nearDistance + (1.0f - g.fadeOutThreshold) * (farDistance - nearDistance);
		const float divisor = g.fadeTypeDivisors[type];
		// x = distance * lodFactor / divisor, or distance * the default scale when the divisor is not positive.
		const float distance = divisor > 0.0f ? limit * divisor : -(limit / g.fadeDefaultScale);
		return std::isfinite(distance) ? distance : 0.0f;
	}

	void RegisterWriters(Api::InstallContext& a_context)
	{
		// The last observer, so the tables publish after the others' updateEntry. Without the update entry no hooks go in.
		if (!a_context.RegisterOwnedRootsObserver({ .updateEntry = &WriteFadeWriters }))
			return;
		InstallWriterHooks();
		RegisterTicketPart(TicketPart::AnimatedFades, &TakeAnimatedPart, &FoldAnimatedParts);
	}

	namespace
	{
		[[maybe_unused]] const bool g_fadeWriterHolders = Snapshot::Holders::Register({ .name = "DCLF.FadeWriters.Tables", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::Game, .count = [] { return Snapshot::Holders::Count{ .items = retiredTables.size() + (fadeWriterTablesHeld ? 1u : 0u) }; }, .holds = "the fade writers' published tables, and replaced ones a running tail may still read" });
	}
}
