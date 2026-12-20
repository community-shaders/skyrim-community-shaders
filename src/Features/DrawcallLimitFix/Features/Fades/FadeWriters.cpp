// Fade writer hooks. Threads involved: the main thread at Main::Update's entry and in the game half (the animated batch),
// animation job threads, cull threads in the OnVisible detours, and the render side reading its ticket's batch.

#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"  // WriteFadeStores
#include "Snapshot/Holders.h"
#include "Utils/Zones.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeRoots.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesInternal.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesAddresses.h"

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "RenderGraph/Async/EventQueue.h"
#include "Simulation/Lane/Lane.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <memory>
#include <utility>

namespace DCLF::Features::Fades
{
	namespace
	{
		using namespace Engine;

		// Field offsets are the same on SE and AE. These are fields BSFadeNode::OnVisible (AE 0x141479f50) reads.
		constexpr std::uint32_t kFlagFadeSettled = 1u << 15;
		constexpr std::size_t kFadeAmount = 0x100;
		constexpr std::size_t kCurrentFade = 0x130;
		constexpr SceneRenderer::Engine::Offset kAnimatedFadeCallSite{ { 19384, 0xe4 }, { 18972, 0xe4 } };  // FUN_1402cff60 (UpdateAnimationJob) -> FUN_14147a160
		constexpr SceneRenderer::Engine::Offset kNodeOnVisible{ { 70307 }, { 68956 } };  // NiNode::OnVisible
		constexpr std::size_t kNodeWorldZ = 0xEC;                 // NiAVObject::world.translate.z
		constexpr std::size_t kProcessCameraUpdates = 0x11C;      // byte: NiCullingProcess::cameraRelatedUpdates
		constexpr std::size_t kFadeLodType = 0x153;               // byte, LOD type in the low nibble
		constexpr std::size_t kLodMetric = 0x144;                 // float

		// Lock-free queue of the animation job's fade updates. The inputs are the same for every call in one animation update.
		// The first caller claims and publishes them. Later callers compare and set animatedVaried if they differ.
		// Only the game half drains it (TakeAnimatedPart), after the update's animation jobs. Nothing pushes from its frame start
		// to the next Main::Update's jobs, apart from rare late updates during the list jobs, which the next ticket takes.
		RenderGraph::Frame::EventQueue<AnimatedFadeRoot> animatedNodes;
		enum : std::uint32_t
		{
			kAnimatedEmpty,
			kAnimatedWriting,
			kAnimatedPublished
		};
		std::atomic<std::uint32_t> animatedState{ kAnimatedEmpty };
		AnimatedFadeInputs animatedInputs{};  // written by the claimer only, read once published
		std::atomic<std::uint32_t> animatedVaried{ 0 };
		RenderGraph::Frame::EventQueue<AnimatedFadeInputs, 64> animatedUnpublished;  // inputs seen before the claimer published, compared at drain
		std::uint64_t batchSerial = 0;                                               // game thread
		std::atomic<std::uint64_t> takenSerial{ 0 };                                 // render side: the newest batch a render took
		// Immutable tables published at Main::Update's entry. The main pass's readers (its cull and frame jobs) end before the next
		// entry. The overlapped lane's tail (lists 5-7 on job threads) runs across it and may still read the tables it loaded, so
		// tables replaced while a tail runs are kept until that tail is joined (retiredTables).
		std::atomic<const void*> fadeWriterTables{ nullptr };
		std::shared_ptr<const void> fadeWriterTablesHeld;  // main thread
		/** @brief Replaced tables a running tail may still read. Freed once Simulation::Lane::TailJoins() moves past joins. */
		struct RetiredTables
		{
			std::shared_ptr<const void> tables;
			std::uint64_t joins = 0;
		};
		std::vector<RetiredTables> retiredTables;           // main thread
		std::atomic<std::size_t> writerRoots{ 0 };          // the published tables' root count, for the counts on any thread
		std::atomic<std::uint64_t> onVisibleFadeSkipped{ 0 };
		std::atomic<std::uint64_t> gateFadeSkipped{ 0 };

		/** @brief Null before the family's first write. */
		const Scene::FadeRootTables* RootsOf(const void* a_tables)
		{
			return static_cast<const SceneTables*>(a_tables)->families.Columns<Scene::FadeRootTables>(Scene::FadeRootFamilyId());
		}

		/** @brief Main thread, at Main::Update's entry. No tail starts before this returns: tails start in the lane step, later in the update. */
		void PublishWriterTables()
		{
			std::shared_ptr<const void> tables = Scene::FrameView::Get().AcceptedTables();
			const auto* roots = tables ? RootsOf(tables.get()) : nullptr;
			writerRoots.store(roots ? roots->fadeRootIndex.size() : 0, std::memory_order_relaxed);
			// A tail that starts later in this update loads the new tables.
			fadeWriterTables.store(tables.get(), std::memory_order_release);
			const bool tail = Simulation::Lane::TailOutstanding();
			const std::uint64_t joins = Simulation::Lane::TailJoins();
			// A tail outstanding when an entry was retired has been joined once the count moved, or once no tail runs.
			std::erase_if(retiredTables, [&](const RetiredTables& a_retired) { return !tail || a_retired.joins != joins; });
			// The main pass's readers have ended. Only a running tail can still hold the old tables.
			if (tail && fadeWriterTablesHeld && fadeWriterTablesHeld != tables)
				retiredTables.push_back({ std::move(fadeWriterTablesHeld), joins });
			fadeWriterTablesHeld = std::move(tables);
		}

		/** @brief Queues the update and returns whether DCLF writes the root. */
		bool NoteAnimatedFade(const void* a_node, const float* a_camera)
		{
			// An unlisted node is left to the engine. If it is listed later, its seed already includes this update.
			bool written = false;
			if (const auto* tables = fadeWriterTables.load(std::memory_order_acquire)) {
				if (const auto* roots = RootsOf(tables)) {
					if (const auto it = roots->fadeRootIndex.find(a_node); it != roots->fadeRootIndex.end() && it->second < roots->fadeRoots.size()) {
						const auto& row = roots->fadeRoots[it->second];
						written = (row.bits & kFadeRootWritten) != 0;
						animatedNodes.Push({ a_node, it->second, row.generation });
					}
				}
			}
			// a_camera is the world root camera's position and lodAdjust.
			if (!a_camera)
				return written;
			const AnimatedFadeInputs inputs{ { a_camera[0], a_camera[1], a_camera[2] }, a_camera[3], Global<std::int32_t>(Address::kFadeFrameCounter), Global<float>(Address::kFadeStepTime), 1u };
			std::uint32_t state = animatedState.load(std::memory_order_acquire);
			if (state == kAnimatedEmpty && animatedState.compare_exchange_strong(state, kAnimatedWriting, std::memory_order_acquire)) {
				animatedInputs = inputs;
				animatedState.store(kAnimatedPublished, std::memory_order_release);
				return written;
			}
			if (state == kAnimatedPublished) {
				if (std::memcmp(&inputs, &animatedInputs, offsetof(AnimatedFadeInputs, valid)) != 0)
					animatedVaried.store(1, std::memory_order_relaxed);
				return written;
			}
			// Claimed but not yet published. Compare at drain time.
			animatedUnpublished.Push(inputs);
			return written;
		}

		/**
		 * @brief FUN_1402cff60's call of FUN_14147a160. The animation job updates the fade of animated nodes the cull did not reach.
		 * FadeStateCS repeats it on the GPU, so the engine's store is skipped on DCLF-written roots.
		 */
		struct AnimatedFade
		{
			static void thunk(void* a_node, float a_amount, const float* a_camera)
			{
				if (NoteAnimatedFade(a_node, a_camera)) {
					gateFadeSkipped.fetch_add(1, std::memory_order_relaxed);
					return;
				}
				func(a_node, a_amount, a_camera);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief BSFadeNode::OnVisible (AE 0x141479f50) with the same control flow but none of its stores.
		 * The fade update, the type-6 step and the +0x13C store are skipped.
		 */
		void WrittenFadeOnVisible(void* a_node, RE::NiCullingProcess* a_process, std::int32_t a_arg)
		{
			using NodeOnVisible = void (*)(void*, RE::NiCullingProcess*, std::int32_t);
			static const auto children = reinterpret_cast<NodeOnVisible>(REL::Module::get().base() + kNodeOnVisible);
			const float one = Global<float>(Address::kFloatOne);
			const float amount = At<float>(a_node, kFadeAmount);
			const bool settled = (At<std::uint32_t>(a_node, kObjectFlags) & kFlagFadeSettled) && amount == one && At<float>(a_node, kCurrentFade) == one;
			if (!Global<std::uint8_t>(Engine::Address::kFadesOn) || settled) {
				children(a_node, a_process, a_arg);
				return;
			}
			if (At<std::uint8_t>(a_process, kProcessCameraUpdates) && (At<std::uint8_t>(a_node, kFadeLodType) & 0xF) == 6 &&
				!(Global<float>(Engine::Address::kFadeSpecialA) != Global<float>(Engine::Address::kFadeSpecialB))) {
				children(a_node, a_process, a_arg);
				return;
			}
			if (At<float>(a_node, kCurrentFade) <= 0.0f || amount == 0.0f)
				return;
			children(a_node, a_process, a_arg);
		}

		struct FadeOnVisible
		{
			static void thunk(void* a_node, RE::NiCullingProcess* a_process, std::int32_t a_arg)
			{
				if (!FadeWrittenByDclf(a_node)) {
					func(a_node, a_process, a_arg);
					return;
				}
				onVisibleFadeSkipped.fetch_add(1, std::memory_order_relaxed);
				WrittenFadeOnVisible(a_node, a_process, a_arg);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSLeafAnimNode::OnVisible (AE 0x14147c9c0). Skips the leaf LOD step and the +0x13C store. */
		struct LeafOnVisible
		{
			static void thunk(void* a_node, RE::NiCullingProcess* a_process, std::int32_t a_arg)
			{
				if (!FadeWrittenByDclf(a_node)) {
					func(a_node, a_process, a_arg);
					return;
				}
				onVisibleFadeSkipped.fetch_add(1, std::memory_order_relaxed);
				WrittenFadeOnVisible(a_node, a_process, a_arg);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSTreeNode::OnVisible (AE 0x14147d3c0). Keeps the height test and skips the LOD stores at +0x153 and +0x14C. */
		struct TreeOnVisible
		{
			static void thunk(void* a_node, RE::NiCullingProcess* a_process, std::int32_t a_arg)
			{
				if (!FadeWrittenByDclf(a_node)) {
					func(a_node, a_process, a_arg);
					return;
				}
				onVisibleFadeSkipped.fetch_add(1, std::memory_order_relaxed);
				if (At<std::uint8_t>(a_process, Address::kProcessTreeHeightTest) && Global<std::uint8_t>(Address::kTreeHeightTestOn) &&
					At<float>(a_node, kNodeWorldZ) - Global<float>(Address::kTreeHeightBase) > Global<float>(Address::kTreeHeightLimit))
					return;
				WrittenFadeOnVisible(a_node, a_process, a_arg);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief BSPSysLODModifier::Update scales a particle system's emission and sizes by its fade node's LOD metric, which the engine's
		 * cull writes. DCLF's writes go to the node only with a fade's events, so it is brought up to date here. Job threads.
		 */
		struct ParticleLod
		{
			static bool thunk(RE::NiPSysModifier* a_modifier, float a_time, RE::NiPSysData* a_data, RE::NiPoint3* a_positions, RE::NiPoint3* a_radii, RE::NiColorA* a_rotations)
			{
				if (const RE::NiParticles* system = a_modifier->target) {
					const auto* property = system->GetGeometryRuntimeData().shaderProperty.get();
					// Several systems under one node may store at once, all nearly the same value.
					if (auto* node = property ? Lifetime::FadeNodeOf(*system, property) : nullptr; node && !(FlagsOf(node) & kFlagFadeSettled))
						std::atomic_ref<float>(At<float>(node, kLodMetric)).store(FadeState::MetricNow(*node), std::memory_order_relaxed);
				}
				return func(a_modifier, a_time, a_data, a_positions, a_radii, a_rotations);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief All or none. A root whose engine writer still ran would have two writers. */
		void InstallWriterHooks()
		{
			const auto base = REL::Module::get().base();
			stl::write_thunk_call<AnimatedFade>(base + kAnimatedFadeCallSite);
			// Detours rather than vtable patches, so subclass vtables and FadeState::PlanOf still see the engine's addresses.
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
		// Each hook calls on for roots DCLF does not write, so another plugin's hook is skipped only for DCLF-written roots.
		constexpr std::string_view kWritten = "for roots DCLF writes";
		HookSites::RequireSkippingCall("the animation job's fade update", base + kAnimatedFadeCallSite, kWritten, base + Engine::Address::kFadeUpdate);
		HookSites::RequireKnown("the fade OnVisibles", Address::kFadeOnVisible.Known() && Address::kLeafOnVisible.Known() && Engine::Address::kTreeOnVisible.Known());
		if (Address::kFadeOnVisible.Known() && Address::kLeafOnVisible.Known() && Engine::Address::kTreeOnVisible.Known()) {
			HookSites::RequireSkippingEntry("BSFadeNode::OnVisible", base + Address::kFadeOnVisible, kWritten);
			HookSites::RequireSkippingEntry("BSLeafAnimNode::OnVisible", base + Address::kLeafOnVisible, kWritten);
			HookSites::RequireSkippingEntry("BSTreeNode::OnVisible", base + Engine::Address::kTreeOnVisible, kWritten);
		}
	}

	void WriteFadeWriters()
	{
		// Publish the writer set before writing, so the engine writers skip the same roots the write-back covers.
		PublishWriterTables();
		WriteFadeStores([](const void* a_root) { return FadeWrittenByDclf(a_root); });
	}

	bool FadeWrittenByDclf(const void* a_node)
	{
		const auto* tables = fadeWriterTables.load(std::memory_order_acquire);
		return tables && WrittenByTables(tables, a_node);
	}

	bool WrittenByTables(const void* a_tables, const void* a_node)
	{
		const auto* roots = RootsOf(a_tables);
		if (!roots)
			return false;
		const auto it = roots->fadeRootIndex.find(a_node);
		return it != roots->fadeRootIndex.end() && it->second < roots->fadeRoots.size() && (roots->fadeRoots[it->second].bits & kFadeRootWritten);
	}

	FadeWriterCounts TakeFadeWriterCounts()
	{
		FadeWriterCounts c;
		c.onVisibleSkipped = onVisibleFadeSkipped.exchange(0, std::memory_order_relaxed);
		c.gateSkipped = gateFadeSkipped.exchange(0, std::memory_order_relaxed);
		c.roots = writerRoots.load(std::memory_order_relaxed);
		return c;
	}

	FadeWriterCounts PeekFadeWriterCounts()
	{
		FadeWriterCounts c;
		c.onVisibleSkipped = onVisibleFadeSkipped.load(std::memory_order_relaxed);
		c.gateSkipped = gateFadeSkipped.load(std::memory_order_relaxed);
		c.roots = writerRoots.load(std::memory_order_relaxed);
		return c;
	}

	namespace
	{
		std::shared_ptr<const AnimatedBatch> observerBatch;  // render side
		std::vector<std::uint32_t> stampScratch;             // render side, per slot, zero between counts

		/** @brief Game half. Drains the queue into a_batch. The animation jobs ran before the frame start, so their updates are complete. */
		void DrainAnimatedFades(AnimatedBatch& a_batch)
		{
			animatedNodes.Drain([&](AnimatedFadeRoot&& a_root) { a_batch.roots.push_back(a_root); });
			if (animatedState.load(std::memory_order_acquire) == kAnimatedPublished) {
				a_batch.inputs = animatedInputs;
				a_batch.inputs.varied = animatedVaried.load(std::memory_order_relaxed);
			}
			animatedUnpublished.Drain([&](AnimatedFadeInputs&& a_inputs) {
				if (a_batch.inputs.valid && std::memcmp(&a_inputs, &a_batch.inputs, offsetof(AnimatedFadeInputs, valid)) != 0)
					a_batch.inputs.varied = 1;
			});
			animatedVaried.store(0, std::memory_order_relaxed);
			animatedState.store(kAnimatedEmpty, std::memory_order_release);
		}

		/** @brief The game half's capture (TicketPart::AnimatedFades). Null when nothing was queued. */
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
		 * @brief A ticket no render took hands its updates to the next one, as the main fade step counts every update the adopted
		 * snapshot stands for. The older batch's inputs stand for all, as within one update. Each root is kept once with its update
		 * count, so a long render stall folds into a batch no larger than the roots that animated.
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
				else
					folded->inputs.varied |= fresh.inputs.varied;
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
		// A repeat renders the same ticket: its updates were stepped once already.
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
		// Reads captured globals, never live engine memory.
		const auto& g = FrameGlobals::Current();
		// The fade value has no distance term here (FUN_14147b110 returns 1).
		if (!g.fadesOn || !g.fadeLodUpdates)
			return 0.0f;
		const std::uint32_t type = a_root.fadeType;
		// Type 8 fades even out of view, and the type-6 branch never fades out. The engine draws both as soon as they come into view.
		if (type == 8 || (type == 6 && g.fadeSpecialA == g.fadeSpecialB))
			return 0.0f;
		const float mult = g.fadeDistanceMult;
		const float nearDistance = mult * a_root.fadeNear;
		const float farDistance = mult * a_root.fadeFar;
		if (!(farDistance > nearDistance))
			return 0.0f;  // the fade value never falls below 1
		// The fade value 1 - (x - near) / (far - near), x the scaled distance, reaches the threshold at x = limit.
		const float limit = nearDistance + (1.0f - g.fadeOutThreshold) * (farDistance - nearDistance);
		const float divisor = g.fadeTypeDivisors[type];
		// x = distance * lodFactor / divisor, or distance * the default scale when the divisor is not positive.
		const float distance = divisor > 0.0f ? limit * divisor : -(limit / g.fadeDefaultScale);
		return std::isfinite(distance) ? distance : 0.0f;
	}

	void RegisterWriters(Api::InstallContext& a_context)
	{
		// Must be the last observer, so the writer tables publish after the other observers' updateEntry.
		// Without the entry ownership no hooks go in.
		if (!a_context.RegisterOwnedRootsObserver({ .updateEntry = &WriteFadeWriters }))
			return;
		InstallWriterHooks();
		RegisterTicketPart(TicketPart::AnimatedFades, &TakeAnimatedPart, &FoldAnimatedParts);
	}

	namespace
	{
		[[maybe_unused]] const bool g_fadeWriterHolders = Snapshot::Holders::Register({ .name = "DCLF.FadeWriters.Tables", .bound = Snapshot::Holders::Bound::Frame,
			.side = Snapshot::Holders::Side::Game,
			.count = [] { return Snapshot::Holders::Count{ .items = retiredTables.size() + (fadeWriterTablesHeld ? 1u : 0u) }; },
			.holds = "the fade writers' published tables, and replaced ones a running tail may still read" });
	}
}
