// The CPU-driven pipeline's draw sites. Culls are dispatched at each trigger, and each site epoch's late pass records its draws.

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/Native.h"
#include "SceneRenderer/Api/DeferredRanges.h"
#include "SceneRenderer/Extensions/MainRanges.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/Direct/IndexContents.h"
#include "SceneRenderer/Render/Direct/SiteFrame.h"
#include "SceneRenderer/Render/Direct/ViewSites.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Render/Revision/Shapes.h"
#include "SceneRenderer/Render/Snapshot/ViewBatches.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Snapshot/Holders.h"
#include "Utils/Clocks.h"
#include "Utils/SoleOwner.h"
#include "Utils/ThreadSide.h"
#include "Utils/Zones.h"

#include <ORGModuleServices/BackingPool.h>
#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Resources/Buffers/Buffer.h>
#include <Tracy/Tracy.hpp>
#include <rhi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

namespace SceneRenderer::Direct
{
	std::uint64_t IndexContentsSerial(const std::vector<std::uint64_t>& a_contents)
	{
		static std::mutex s_lock;
		static std::vector<std::uint64_t> s_last;
		static std::uint64_t s_serial = 0;
		std::scoped_lock held(s_lock);
		if (!s_serial || a_contents != s_last) {
			s_last = a_contents;
			++s_serial;
		}
		return s_serial;
	}
}

namespace SceneRenderer::Direct::detail
{
	State& S()
	{
		static State state;
		return state;
	}

	/** @brief The calling thread's cull arena, one per slot of the frame-job arena where culls run. One thread holds a slot at a time. */
	CullArena& WorkerOf(FrameSlot& a_slot)
	{
		const auto slot = ::RenderGraph::Frame::Executor::CurrentArenaSlot();
		if (!slot || *slot >= a_slot.arenas.size())
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("a CPU-pipeline cull ran outside the frame-job arena's {} slots (slot {})", a_slot.arenas.size(),
														   slot ? static_cast<std::int64_t>(*slot) : -1));
		return a_slot.arenas[*slot];
	}

	CulledQueue* QueueOf(FrameSlot& a_slot)
	{
		if (a_slot.queuesUsed == a_slot.queues.size())
			a_slot.queues.push_back(std::make_unique<CulledQueue>());
		return a_slot.queues[a_slot.queuesUsed++].get();
	}

	SiteView& NewView(FrameSlot& a_slot, SiteRun& a_run, ViewType a_type, const CullView& a_view, bool a_depthPass)
	{
		DCLF_ZONE("CS.DCLF.Cpu.NewView");
		auto& view = a_slot.views.emplace_back();
		view.type = a_type;
		view.view = a_view;
		view.depthPass = a_depthPass;
		view.list = &a_slot.set->List(a_type);
		view.queue = QueueOf(a_slot);
		view.arrived.assign(view.list->size(), nullptr);
		a_run.views.push_back(&view);
		Add(a_slot.counters.batches[static_cast<std::size_t>(a_type)], static_cast<std::uint32_t>(view.list->size()));
		return view;
	}

	/** @brief Render thread. Copies the index pool's first indices into the slot, once a frame. */
	void TakePoolFirsts(FrameSlot& a_slot, const Draws::IndexPool* a_pool)
	{
		if (a_slot.poolFirstsTaken || !a_pool || !a_slot.set)
			return;
		a_slot.poolFirstsTaken = true;
		const bool sameGeometry = a_slot.set->geometrySerial && a_slot.set->geometrySerial == a_slot.poolFirstsGeometry;
		if (sameGeometry && a_slot.poolFirstsSerial == a_pool->firstsSerial && a_pool->firstsSerial) {
			a_slot.counters.staleGeometry += a_slot.poolFirstsStale;
			return;
		}
		DCLF_ZONE("CS.DCLF.Cpu.TakePoolFirsts");
		const auto stale = CurrentFirsts(std::span<const std::uint64_t>(a_slot.set->indexContents), std::span<const Draws::IndexPool::Range>(a_pool->slots),
			std::span<const std::uint32_t>(a_pool->slotFirst), Draws::IndexPool::kNoRange, a_slot.poolFirsts);
		a_slot.counters.staleGeometry += stale;
		a_slot.poolFirstsStale = stale;
		a_slot.poolFirstsGeometry = a_slot.set->geometrySerial;
		a_slot.poolFirstsSerial = a_pool->firstsSerial;
	}

	/** @brief Render thread. What a main site's recordings bind, immutable while they read it. */
	void MainBindings(std::vector<std::shared_ptr<const void>>& a_holds, std::span<const std::uint32_t> a_poolFirsts, SiteRun& a_run, const MainCommitInputs& a_inputs)
	{
		auto& b = a_run.bindings;
		const auto& shape = *a_inputs.shape;
		b.resourceHeap = shape.resourceHeap;
		b.samplerHeap = shape.samplerHeap;
		b.main = &shape.indirect;
		if (a_inputs.adopted && a_inputs.resources->pool)
			if (auto version = a_inputs.adopted->Find(*a_inputs.resources->pool->indices); version && version->buffer) {
				b.indexPool = version->buffer->GetAPIResource().GetHandle();
				a_holds.push_back(std::move(version));
			}
		b.poolFirsts = a_poolFirsts;
		b.framePush = Draws::MainFramePushWords(a_inputs.resources->frameConstantsAddress, a_inputs.resources->frameConstantsRef, a_inputs.resources->frameBlocks.get());
		if (std::shared_ptr<const void> table; Draws::HeldFrameWords(b.framePush, a_inputs.resources->frameBlocks.get(), table), table)
			a_holds.push_back(std::move(table));
		a_run.refractionBindings = b;
		std::uint32_t push[kShadowPushWords]{};
		Draws::MainShadowLayoutPush(a_inputs.resources->frameConstantsAddress, a_inputs.resources->frameConstantsRef, push);
		a_run.refractionBindings.lodFadeFrame = Draws::LodFadeFrameAddress(a_inputs.resources->frameConstantsAddress);
		// D3D12's refraction stage reads these through heap indices, and device addresses there fault on AMD.
		if (::RenderGraph::Backend::IsD3D12()) {
			if (!a_inputs.resources->frameConstantsRef || !a_inputs.resources->frameBlocks)
				::RenderGraph::Fatal("Drawcall Limit Fix", "the D3D12 refraction draws' frame constants have no buffer view ref or block views");
			Draws::MainShadowLayoutViews(a_inputs.resources->frameConstantsRef, *a_inputs.resources->frameBlocks, push);
			a_run.refractionBindings.lodFadeFrameRef = a_inputs.resources->frameConstantsRef + Draws::LodFadeFrameAddress(0);
		}
		std::copy(std::begin(push), std::end(push), a_run.refractionBindings.shadowPush.begin());
	}

	SiteRun& NewBareRun(FrameSlot& a_slot, Site a_site)
	{
		auto& run = a_slot.runs.emplace_back();
		run.site = a_site;
		run.slot = &a_slot;
		run.device = S().device;
		return run;
	}

	SiteRun& NewRun(FrameSlot& a_slot, Site a_site, const MainCommitInputs& a_inputs)
	{
		auto& run = NewBareRun(a_slot, a_site);
		run.shape = a_inputs.shape;
		run.resources = a_inputs.resources;
		MainBindings(a_slot.holds, a_slot.poolFirsts, run, a_inputs);
		if (a_slot.ownsEpochs && (a_site == Site::Depth || a_site == Site::Colour))
			PrepareFamilies(a_slot, run, a_inputs);
		return run;
	}

	void SetPending(SiteRun& a_run)
	{
		S().pending = &a_run;
	}

	void ArriveColour(FrameSlot& a_slot);

	/** @brief Returns whether the caller is to report the frame's visibility (DiffVisibility) once the draws are handed on. */
	bool CullJob(FrameSlot& a_slot, SiteRun& a_run, SiteView& a_view, const CullFrame& a_frame, std::size_t a_batch)
	{
		DCLF_ZONE("CS.DCLF.Cpu.Cull");
		[[maybe_unused]] const auto viewName = CpuViewName(static_cast<std::size_t>(a_view.type));
		ZoneText(viewName.data(), viewName.size());
		const auto start = Clock::now();
		auto& arena = WorkerOf(a_slot);
		const auto& batch = (*a_view.list)[a_batch];
		const std::uint32_t parity = static_cast<std::uint32_t>(LiveParity(a_frame.frameValuesSeq));
		const bool depthMain = a_run.site == Site::Depth && a_view.type == ViewType::Main && !a_view.focusMark;
		const auto& bindings = a_view.bindings ? *a_view.bindings : a_run.bindings;
		bool lastStamps = false;
		CulledBatch* culled = nullptr;
		if (a_view.colourWords) {
			const CulledBatch* depth = a_batch < a_slot.mainDepthCount ? a_slot.mainDepth[a_batch].load(std::memory_order_acquire) : nullptr;
			if (!depth) {
				depth = &CullBatch(batch, parity, a_view.mainView, a_frame, arena);
				lastStamps = LastStamps(a_view.mainView, a_frame);
			}
			culled = &ColourObjectWords(*depth, a_view.view, a_frame, arena);
		} else {
			culled = &CullBatch(batch, parity, a_view.view, a_frame, arena);
			lastStamps = LastStamps(a_view.view, a_frame);
		}
		if (DrawsIndirect(a_run, a_view)) {
			// A focus mark view's runs bind the mark pipelines, as BeginList does for its direct draws.
			const RecordPass pass = a_view.focusMark ? RecordPass::FocusMark : PassOf(a_view.type, a_view.depthPass);
			const std::uint64_t indices = WriteIndirectDraws(*culled, *a_slot.set, a_view.type, pass, bindings, a_slot.indirect, arena);
			Add(a_slot.counters.indices[static_cast<std::size_t>(a_run.site)], indices);
			Add(a_slot.counters.viewIndices[static_cast<std::size_t>(a_view.type)], indices);
		}
		if (depthMain && a_batch < a_slot.mainDepthCount)
			a_slot.mainDepth[a_batch].store(culled, std::memory_order_release);
		a_view.queue->Push(culled);
		Add(a_slot.counters.cullUs[static_cast<std::size_t>(a_view.type)], MicrosecondsSince(start));
		if (depthMain && a_slot.mainDepthPending.fetch_sub(1, std::memory_order_acq_rel) == 1)
			ArriveColour(a_slot);
		return lastStamps;
	}

	void TakeSortRows(FrameSlot& a_slot, RecordBindings& a_bindings)
	{
		a_bindings.sortRows = {};
		if (a_slot.forwardRows && a_slot.forwardRows->filled.load(std::memory_order_acquire))
			a_bindings.sortRows = a_slot.forwardRows->rows;
		else
			Add(a_slot.counters.unsortedForward, 1u);
	}

	/** @brief Pool. Sorts a staged view's draws once its culls are done. */
	void StageView(FrameSlot& a_slot, SiteRun& a_run, SiteView& a_view)
	{
		DCLF_ZONE("CS.DCLF.Cpu.ForwardSort");
		const auto batches = AwaitAll(a_run, a_view);
		TakeSortRows(a_slot, *a_view.stageBindings);
		a_view.stagedDraws = SortForward(*a_slot.set, *a_view.stageBindings, batches, 0u, 0u);
		a_view.staged.store(true, std::memory_order_release);
		a_view.drawable->Arrive();
	}

	namespace
	{
		/** @brief Any thread. Runs a_work on DCLF's pool. The slot stays open until it is done. */
		template <class Work>
		void DispatchSlotJob(FrameSlot& a_slot, const char* a_name, const char* a_what, Work a_work)
		{
			a_slot.outstanding.fetch_add(1, std::memory_order_acq_rel);
			if (!::RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(::RenderGraph::Frame::DetachedScope(), a_name, [slot = &a_slot, work = std::move(a_work)](const auto&) {
					work();
					slot->outstanding.fetch_sub(1, std::memory_order_acq_rel);
				}))
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the preparation pool refused a CPU-pipeline {}", a_what));
		}

		/** @brief Render thread, before the view's culls are dispatched. Its last cull then sorts its draws. */
		void ArmStage(SiteView& a_view, RecordBindings& a_bindings)
		{
			a_bindings.viewProj = a_view.view.viewProj;
			a_view.stageBindings = &a_bindings;
		}

		/** @brief Recording thread. */
		void AwaitStaged(SiteView& a_view)
		{
			if (a_view.staged.load(std::memory_order_acquire))
				return;
			ThreadSide::ReportRenderWait("the pool's sort of a forward view");
			DCLF_ZONE("CS.DCLF.Cpu.AwaitForwardSort");
			while (!a_view.staged.load(std::memory_order_acquire))
				std::this_thread::yield();
		}
	}

	/** @brief Any thread. Dispatches a view's culls on DCLF's pool. Never inline, since the caller may be the render thread. */
	void DispatchCulls(FrameSlot& a_slot, SiteRun& a_run, SiteView& a_view, const std::shared_ptr<const CullFrame>& a_frame)
	{
		DCLF_ZONE("CS.DCLF.Cpu.DispatchCulls");
		const std::size_t count = a_view.list->size();
		a_view.cullJobs.store(static_cast<std::uint32_t>(count), std::memory_order_release);
		if (!count) {
			if (a_view.stageBindings)
				DispatchSlotJob(a_slot, "dclf cpu forward sort", "forward sort", [slot = &a_slot, run = &a_run, view = &a_view] { StageView(*slot, *run, *view); });
			else
				a_view.drawable->Arrive();
		}
		for (std::size_t batch = 0; batch < count; ++batch) {
			DispatchSlotJob(a_slot, "dclf cpu cull", "cull", [slot = &a_slot, run = &a_run, view = &a_view, frame = a_frame, batch] {
				const bool lastStamps = CullJob(*slot, *run, *view, *frame, batch);
				// The last cull job of a staged view sorts it here. The frame's sort rows were filled before its culls began.
				if (view->cullJobs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
					if (view->stageBindings)
						StageView(*slot, *run, *view);
					else
						view->drawable->Arrive();
				}
				if (lastStamps)
					DiffVisibility(*frame);
			});
		}
	}

	void DispatchSiteCulls(FrameSlot& a_slot, std::function<void()> a_dispatch)
	{
		DispatchSlotJob(a_slot, "dclf cpu site culls", "site's culls", std::move(a_dispatch));
	}

	void CullWithFrame(FrameSlot& a_slot, SiteRun& a_run)
	{
		OnCullFrame(a_slot, [slot = &a_slot, run = &a_run](const std::shared_ptr<const CullFrame>& a_frame) {
			run->cullFrame = a_frame;
			DispatchSiteCulls(*slot, [slot, run, a_frame] {
				for (auto* view : run->views)
					if (!run->marksOnly || !view->focusMark)
						DispatchCulls(*slot, *run, *view, a_frame);
			});
		});
	}

	/** @brief The last arrival dispatches main colour. */
	void ArriveColour(FrameSlot& a_slot)
	{
		if (a_slot.colourGate.fetch_sub(1, std::memory_order_acq_rel) == 1 && a_slot.colourDispatch)
			a_slot.colourDispatch();
	}

	/** @brief Moves queued batches into the arrival slots. The caller holds the view's lock. */
	std::size_t DrainLocked(SiteView& a_view)
	{
		return a_view.queue->Drain([&](const CulledBatch*&& a_batch) {
			a_view.arrived[a_batch->batch->index] = a_batch;
			++a_view.received;
		});
	}

	/** @brief Any recording thread. Drains the view until batch a_index arrives. Null while it has not. */
	const CulledBatch* DrainView(SiteView& a_view, std::size_t a_index)
	{
		std::scoped_lock lock(a_view.consume);
		while (!a_view.arrived[a_index] && DrainLocked(a_view)) {
		}
		return a_view.arrived[a_index];
	}

	/**
	 * @brief Waits for batch a_index. A worker gets a recording only once its culls are in, so there this returns at once. A recording the
	 * render thread makes itself has no such gate. Waiting there breaks the rule that it waits for no job, so it is counted and logged.
	 */
	const CulledBatch& Await(SiteRun& a_run, SiteView& a_view, std::size_t a_index)
	{
		if (const auto* batch = DrainView(a_view, a_index))
			return *batch;
		Add(a_run.slot->counters.waits, 1u);
		ThreadSide::ReportRenderWait("a view's cull");
		DCLF_ZONE("CS.DCLF.Cpu.AwaitBatch");
		for (;;) {
			std::this_thread::yield();
			if (const auto* batch = DrainView(a_view, a_index))
				return *batch;
		}
	}

	std::vector<const CulledBatch*> AwaitAll(SiteRun& a_run, SiteView& a_view)
	{
		std::vector<const CulledBatch*> all;
		all.reserve(a_view.list->size());
		for (std::size_t i = 0; i < a_view.list->size(); ++i)
			all.push_back(&Await(a_run, a_view, i));
		return all;
	}

	SiteRendering::SiteRendering(const char* a_name, std::span<const Attachment> a_colours, const Attachment& a_depth, const Area& a_area)
	{
		if (a_colours.size() > colours.size())
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} has {} colour targets, more than a rendering takes", a_name, a_colours.size()));
		for (std::size_t i = 0; i < a_colours.size(); ++i)
			colours[i] = { .rtv = a_colours[i].view, .resource = a_colours[i].resource };
		depth = { .dsv = a_depth.view, .stencilLoad = rhi::LoadOp::Load, .stencilStore = rhi::StoreOp::Store, .resource = a_depth.resource };
		begin.colors = { colours.data(), static_cast<std::uint32_t>(a_colours.size()) };
		begin.depth = &depth;
		begin.width = a_area.width;
		begin.height = a_area.height;
		begin.x = a_area.x;
		begin.y = a_area.y;
		begin.debugName = a_name;
		begin.minDepth = a_area.minDepth;
		begin.maxDepth = a_area.maxDepth;
	}

	void SiteRendering::ClearDepth()
	{
		depth.depthLoad = rhi::LoadOp::Clear;
		depth.clear.type = rhi::ClearValueType::DepthStencil;
		depth.clear.depthStencil = { 1.0f, 0 };
	}

	Area MainArea(const SiteRun& a_run)
	{
		const auto& shape = *a_run.shape;
		return { .width = shape.width, .height = shape.height, .minDepth = shape.minDepth, .maxDepth = shape.maxDepth };
	}

	std::vector<const CulledBatch*> RecordViewPass(rhi::CommandList& a_list, SiteRun& a_run, SiteView& a_view, rhi::PassBeginInfo a_begin, const RecordBindings& a_bindings)
	{
		auto& slot = *a_run.slot;
		std::vector<const CulledBatch*> batches;
		batches.reserve(a_view.list->size());
		a_list.BeginPass(a_begin);
		RecordContext context{ a_list, *slot.set, a_view.type, a_run.site, a_view.depthPass, a_bindings, slot.counters };
		context.markRef = a_view.focusMark;
		if (DrawsIndirect(a_run, a_view))
			context.indirect = &slot.indirect;
		const bool valid = BeginList(context);
		for (std::size_t i = 0; i < a_view.list->size(); ++i) {
			const auto& batch = Await(a_run, a_view, i);
			batches.push_back(&batch);
			if (valid && batch.count)
				RecordBatch(context, batch);
		}
		a_list.EndPass();
		return batches;
	}

	std::vector<const CulledBatch*> RecordPlainList(rhi::CommandList& a_list, SiteRun& a_run, SiteView& a_view, std::span<const Attachment> a_colours, const Attachment& a_depth,
		const char* a_name)
	{
		const SiteRendering pass(a_name, a_colours, a_depth, MainArea(a_run));
		return RecordViewPass(a_list, a_run, a_view, pass.begin, a_run.bindings);
	}

	/**
	 * @brief Draws each focus target's members again over the main depth with stencil set to its index + 1, as the engine's Main::RenderDepth
	 * marks them for the shadow mask's focus test.
	 */
	void RecordFocusMarks(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets)
	{
		bool recorded = false;
		for (auto* view : a_run.views)
			if (view->focusMark) {
				RecordPlainList(a_list, a_run, *view, {}, a_targets.depth, "DCLF focus marks");
				recorded = true;
			}
		if (recorded)
			a_list.SetStencilRef(0);
	}

	void RecordDepthSite(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets)
	{
		if (a_run.main)
			RecordPlainList(a_list, a_run, *a_run.main, {}, a_targets.depth, "DCLF direct depth");
		RecordFamilies(a_list, a_run, a_targets, true);
		RecordFocusMarks(a_list, a_run, a_targets);
		RecordHostedDepthViews(a_list, a_run, a_targets);
	}

	void RecordColourSite(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets)
	{
		auto& slot = *a_run.slot;
		const auto& ranges = Extensions::MainRanges().drawn;
		// Decals are drawn in the decal depth pass first, then in the second pass's groups.
		std::vector<const CulledBatch*> decals;
		if (a_run.decal)
			decals = AwaitAll(a_run, *a_run.decal);
		if (!decals.empty() && Extensions::MainRanges().anyDepthPrepass) {
			a_list.BeginPass(SiteRendering("DCLF direct decal depth", {}, a_targets.depth, MainArea(a_run)).begin);
			RecordContext context{ a_list, *slot.set, ViewType::Decal, Site::Colour, true, a_run.bindings, slot.counters };
			if (BeginList(context))
				for (const auto& range : ranges)
					if (range.depthPrepass && range.slot < Draws::kDecalGroups)
						RecordDecalGroup(context, range.slot, decals);
			a_list.EndPass();
		}
		// Main colour tests depth EQUAL against the depth site's output.
		std::vector<const CulledBatch*> main;
		if (a_run.main)
			main = RecordPlainList(a_list, a_run, *a_run.main, a_targets.colours, a_targets.depth, "DCLF direct colour");
		RecordFamilies(a_list, a_run, a_targets, false);
		if (ranges.empty() || (decals.empty() && main.empty()))
			return;
		a_list.BeginPass(SiteRendering("DCLF direct second pass", a_targets.colours, a_targets.depth, MainArea(a_run)).begin);
		RecordContext decal{ a_list, *slot.set, ViewType::Decal, Site::Colour, false, a_run.bindings, slot.counters };
		RecordContext terrain{ a_list, *slot.set, ViewType::Main, Site::Colour, false, a_run.bindings, slot.counters };
		if (a_run.main && DrawsIndirect(a_run, *a_run.main))
			terrain.indirect = &slot.indirect;
		for (const auto& range : ranges) {
			if (range.slot < Draws::kDecalGroups) {
				if (!decals.empty() && BeginList(decal))
					RecordDecalGroup(decal, range.slot, decals);
			} else if (!main.empty() && BeginList(terrain)) {
				RecordTerrainGroup(terrain, range.slot - Draws::kDecalGroups + 1, main);
			}
		}
		a_list.EndPass();
	}

	void BeginRefractionNormals(rhi::CommandList& a_list, const Attachment& a_target, const Attachment& a_depth, const Area& a_area, bool a_clear, const char* a_name)
	{
		SiteRendering pass(a_name, { &a_target, 1 }, a_depth, a_area);
		auto& colour = pass.colours[0];
		colour.loadOp = a_clear ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
		colour.clear.type = rhi::ClearValueType::Color;
		colour.clear.rgba[0] = colour.clear.rgba[1] = 0.5f;
		colour.clear.rgba[2] = colour.clear.rgba[3] = 0.0f;
		a_list.BeginPass(pass.begin);
	}

	void RecordForwardSite(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets)
	{
		auto& slot = *a_run.slot;
		const std::span<const Attachment> colours(a_targets.colours);
		if (a_run.forward) {
			AwaitStaged(*a_run.forward);
			a_list.BeginPass(SiteRendering("DCLF direct forward", colours.first(Draws::kForwardTargets), a_targets.depth, MainArea(a_run)).begin);
			RecordContext context{ a_list, *slot.set, ViewType::Forward, Site::Forward, false, a_run.bindings, slot.counters };
			if (BeginList(context))
				RecordForward(context, a_run.forward->stagedDraws);
			a_list.EndPass();
		}
		if (const auto& normals = colours[Draws::kForwardTargets]; a_run.refractionView && a_run.refraction && normals.resource.valid()) {
			AwaitStaged(*a_run.refractionView);
			BeginRefractionNormals(a_list, normals, a_targets.depth, MainArea(a_run), true, "DCLF direct refraction normals");
			RecordContext context{ a_list, *slot.set, ViewType::Refraction, Site::Forward, false, a_run.refractionBindings, slot.counters };
			if (BeginList(context))
				RecordForward(context, a_run.refractionView->stagedDraws);
			a_list.EndPass();
		}
	}

	void RecordRangePass(rhi::CommandList& a_list, const SiteRendering& a_pass, const std::function<void()>& a_draws)
	{
		const rhi::GlobalBarrier full = rhi::FullMemoryBarrier();
		a_list.Barriers({ {}, {}, { &full, 1 } });
		a_list.BeginPass(a_pass.begin);
		a_draws();
		a_list.EndPass();
		// A list's reference starts at 0, and later passes on this list expect that.
		a_list.SetStencilRef(0);
	}

	namespace
	{
		/** @brief Takes the run AdoptSiteRun kept for a_run, for one of its passes. Null when the commit opened none of a_site. */
		SiteRun* TakeSiteRun(Site a_site, const org::RunRef& a_run)
		{
			const auto& kept = S().siteRuns;
			const auto adopted = kept.Find(a_run);
			if (!adopted || adopted->run->site != a_site)
				return nullptr;
			auto* const run = adopted->run;
			if (run->passesLeft.fetch_sub(1, std::memory_order_acq_rel) == 1)
				(void)kept.Take(a_run);
			return run;
		}
	}

	void RecordExecutingSite(Site a_site, rhi::CommandList& a_list, const org::RunRef& a_run, const SiteTargets& a_targets, SitePart a_part)
	{
		auto* run = TakeSiteRun(a_site, a_run);
		if (!run || !run->valid)
			return;
		const auto start = Clock::now();
		const auto drawnNow = [&] {
			std::uint32_t drawn = 0;
			for (const auto* view : run->views)
				drawn += std::atomic_ref<std::uint32_t>(run->slot->counters.drawn[static_cast<std::size_t>(view->type)]).load(std::memory_order_relaxed);
			return drawn;
		};
		const std::uint32_t drawnBefore = drawnNow();
		const rhi::GlobalBarrier full = rhi::FullMemoryBarrier();
		a_list.Barriers({ {}, {}, { &full, 1 } });
		const std::size_t siteIndex = static_cast<std::size_t>(run->site);
		switch (run->site) {
		case Site::Shadow:
			RecordShadowSite(a_list, *run, a_targets);
			break;
		case Site::Depth:
			// The graph draws the rest of a GPU-driven frame.
			if (run->slot->ownsEpochs)
				RecordDepthSite(a_list, *run, a_targets);
			else
				RecordFocusMarks(a_list, *run, a_targets);
			break;
		case Site::Colour:
			RecordColourSite(a_list, *run, a_targets);
			break;
		case Site::Forward:
			RecordForwardSite(a_list, *run, a_targets);
			break;
		case Site::FirstPerson:
			RecordFirstPersonSite(a_list, *run, a_targets, a_part);
			break;
		default:
			break;
		}
		auto& slot = *run->slot;
		// A run drawn in two parts counts once, with the first.
		if (a_part != SitePart::Forward || !slot.ownsEpochs) {
			Add(slot.counters.siteRuns[siteIndex], 1u);
			if (drawnNow() == drawnBefore)
				Add(slot.counters.siteEmpty[siteIndex], 1u);
		}
		Add(slot.counters.recordUs[siteIndex], MicrosecondsSince(start));
	}

	namespace
	{
		/**
		 * @brief Render thread. Destroys a retired frame on the pool, because BasicRHI, ORG and DCLF deletions take locks. Here only if the pool
		 * refuses it at shutdown.
		 */
		void ReleaseLater(std::unique_ptr<SlotFrame> a_frame)
		{
			// Shared because a task must be copyable. The body destroys the frame, so no task copy left here does it on this thread.
			auto frame = std::make_shared<std::unique_ptr<SlotFrame>>(std::move(a_frame));
			(void)::RenderGraph::Frame::SharedExecutor().Dispatch(::RenderGraph::Frame::DetachedScope(), ::RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu,
				"dclf cpu frame release", [frame](const auto&) {
					DCLF_ZONE("CS.DCLF.Cpu.ReleaseFrame");
					frame->reset();
				});
		}
	}

	/** @brief Render thread, once a slot's GPU work and pool jobs are done. */
	void Release(FrameSlot& a_slot)
	{
		DCLF_ZONE("CS.DCLF.Cpu.Release");
		// Lets go of a late recording that still waits on the frame's views. No cull runs any more.
		for (auto& view : a_slot.views)
			view.drawable->Open();
		for (auto& run : a_slot.runs)
			run.recordable->Open();
		// What no late pass drained, as when a trigger was not reached.
		for (std::size_t q = 0; q < a_slot.queuesUsed; ++q)
			a_slot.queues[q]->Discard();
		auto& window = S().window;
		const auto& c = a_slot.counters;
		S().lastDrawn = c.drawn;
		for (std::size_t v = 0; v < kViewTypes; ++v) {
			window.sum.batches[v] += c.batches[v];
			window.sum.drawn[v] += c.drawn[v];
			window.sum.cullUs[v] += c.cullUs[v];
			window.sum.viewIndices[v] += c.viewIndices[v];
		}
		for (std::size_t site = 0; site < kSites; ++site) {
			window.sum.recordUs[site] += c.recordUs[site];
			window.sum.indices[site] += c.indices[site];
			window.sum.siteRuns[site] += c.siteRuns[site];
			window.sum.siteEmpty[site] += c.siteEmpty[site];
		}
		window.sum.waits += c.waits;
		window.sum.staleGeometry += c.staleGeometry;
		window.sum.unsortedForward += c.unsortedForward;
		window.sum.binds += c.binds;
		window.sum.sameBinds += c.sameBinds;
		window.sum.pushes += c.pushes;
		window.sum.indirects += c.indirects;
		for (auto& arena : a_slot.arenas)
			arena.Reset();
		a_slot.queuesUsed = 0;
		ReleaseLater(std::make_unique<SlotFrame>(std::exchange(static_cast<SlotFrame&>(a_slot), SlotFrame{})));
	}

	/** @brief Render thread, once a slot's GPU work is done. False while its pool jobs still run, and then it is asked again. */
	bool TryRelease(FrameSlot& a_slot)
	{
		// A continuation that starts after this does nothing, so once no job is left none will touch the slot.
		if (!std::exchange(a_slot.closed, true))
			a_slot.generation.fetch_add(1, std::memory_order_seq_cst);
		if (a_slot.outstanding.load(std::memory_order_seq_cst))
			return false;
		Release(a_slot);
		return true;
	}

	namespace
	{
		std::unique_ptr<FrameSlot> NewSlot()
		{
			auto slot = std::make_unique<FrameSlot>();
			slot->arenas = std::vector<CullArena>(::RenderGraph::Frame::SharedExecutor().FrameJobs());  // where culls run
			return slot;
		}

		/** @brief Render thread. The slot's sort rows, emptied. If an upload job still holds the old ones, the slot gets others. */
		std::shared_ptr<ForwardRows> NewForwardRows(FrameSlot& a_slot)
		{
			if (a_slot.forwardRows && Util::SoleOwner(a_slot.forwardRows)) {
				a_slot.forwardRows->filled.store(false, std::memory_order_relaxed);
			} else {
				a_slot.forwardRows = std::make_shared<ForwardRows>();
			}
			return a_slot.forwardRows;
		}

		/** @brief Render thread. What the slot's frame drew retires with everything submitted so far. */
		void CloseSlot(FrameSlot& a_slot)
		{
			a_slot.retirePoint = ::RenderGraph::Frame::Retirement::SubmittedPoint();
			a_slot.retireNoted = true;
			if (a_slot.set)
				Draws::BindViewBatches(*a_slot.set, a_slot.retirePoint);
		}

		/**
		 * @brief Render thread. Releases the slots that are done, without waiting. A slot's point is taken after the frame's last submission,
		 * and the clock passes it once the host has retired every submission up to it on every queue. A pass that records from the slot on
		 * a worker does so before its epoch is submitted, so then no recording and no GPU work reads the slot. TryRelease checks the pool jobs.
		 */
		void ReleaseCompletedSlots()
		{
			const std::uint64_t completed = ::RenderGraph::Frame::Retirement::Clock()->Completed();
			for (auto& slot : S().slots)
				if (slot->used && slot->retireNoted && completed >= slot->retirePoint)
					(void)TryRelease(*slot);
		}

		/** @brief Render thread. Reused or new, never a wait. */
		FrameSlot& TakeSlot()
		{
			auto& slots = S().slots;
			for (auto& slot : slots)
				if (!slot->used)
					return *slot;
			return *slots.emplace_back(NewSlot());
		}
	}

	bool HandOffRun(SiteRun& a_run)
	{
		auto& s = S();
		// Culls start when the frame's CullFrame is published, so without an upload job to do that they never would.
		if (!CullFramePromised(a_run.slot->sceneFrame)) {
			++s.window.forwardSkipped;
			return false;
		}
		HandOffRunNow(a_run);
		return true;
	}

	void HandOffRunNow(SiteRun& a_run)
	{
		// For AdoptSiteRun.
		S().handedOff = &a_run;
	}

	namespace
	{
		constexpr std::uint32_t kMinimumIndirectDraws = 1u << 15;

		/** @brief Render thread. A signature of draws at a draw record's stride. A null layout suits arguments that write no root constants. */
		void MakeDrawSignature(std::span<const rhi::IndirectArg> a_args, rhi::PipelineLayoutHandle a_layout, rhi::CommandSignaturePtr& a_out)
		{
			rhi::CommandSignatureDesc desc{};
			desc.args = { a_args.data(), static_cast<std::uint32_t>(a_args.size()) };
			desc.byteStride = IndirectDrawStride();
			if (S().device.CreateCommandSignature(desc, a_layout, a_out) != rhi::Result::Ok || !a_out)
				::RenderGraph::Fatal("Drawcall Limit Fix", "a signature of the CPU pipeline's indirect draws could not be made");
		}

		/** @brief Render thread, once. A root constant argument names its root signature, so each layout the recorders bind needs its own. */
		void EnsureLayoutSignatures(const DirectDrawLayouts& a_layouts)
		{
			auto& s = S();
			if (s.layoutSignatures.back().signature)
				return;
			rhi::IndirectArg args[2]{};
			args[0].kind = rhi::IndirectArgKind::Constant;
			args[0].u.rootConstants = { 0, kDrawPushInstance, 1 };
			args[1].kind = rhi::IndirectArgKind::DrawIndexed;
			const std::array<rhi::PipelineLayoutHandle, 2> bound{ a_layouts.main, a_layouts.shadow };
			for (std::size_t i = 0; i < bound.size(); ++i) {
				auto& entry = s.layoutSignatures[i];
				entry.layout = bound[i];
				MakeDrawSignature(args, bound[i], entry.signature);
			}
		}

		/** @brief Render thread. Sized to what the slot's last frame used, plus slack. */
		void EnsureDrawBuffer(FrameSlot& a_slot)
		{
			auto& s = S();
			const std::uint32_t reserved = a_slot.drawCursor.exchange(0, std::memory_order_relaxed);
			// Without pipelines nothing draws. The slot's next frame tries again.
			const auto layouts = GetDirectDrawLayouts();
			if (!layouts.main.valid() || !layouts.shadow.valid())
				return;
			if (!s.indirectSignature) {
				rhi::IndirectArg draw{};
				draw.kind = rhi::IndirectArgKind::DrawIndexed;
				MakeDrawSignature({ &draw, 1 }, {}, s.indirectSignature);
			}
			if (::RenderGraph::Backend::BoundDrawRows() && !s.rowsSignature)
				MakeDrawSignature(BoundRowsDrawArguments(), layouts.main, s.rowsSignature);
			// D3D12 below Shader Model 6.8 writes the instance word through a per-layout signature.
			const bool instanceWord = ::RenderGraph::Backend::D3D12InstanceWord();
			if (instanceWord)
				EnsureLayoutSignatures(layouts);
			if (a_slot.drawBuffer && reserved <= a_slot.indirect.capacity)
				return;
			const std::uint32_t capacity = std::max(kMinimumIndirectDraws, reserved + reserved / 4);
			a_slot.indirect = {};
			// D3D12 refuses unordered access on an upload-heap buffer.
			const bool unordered = !::RenderGraph::Backend::IsD3D12();
			a_slot.drawBuffer = org::Buffer::CreateShared(rhi::ContentLifetime::Transient, rhi::HeapType::HostVisibleCoherent, std::uint64_t(capacity) * IndirectDrawStride(), unordered);
			a_slot.drawBuffer->SetName("cs.dclf.cpu.indirect-draws");
			auto resource = a_slot.drawBuffer->GetAPIResource();
			void* mapped = nullptr;
			resource.Map(&mapped);
			// Only the CPU writes the draws, before their passes are submitted, so the graph has nothing to order.
			const RenderGraph::BufferRef ref = RenderGraph::MakeBufferRef(s.device, resource.GetHandle(), IndirectDrawPrefix(), std::source_location::current());
			if (!mapped || !ref)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the CPU pipeline's indirect draws' buffer has no {}", mapped ? "buffer view ref" : "mapping"));
			a_slot.indirect = { s.indirectSignature->GetHandle(), instanceWord ? std::span<const LayoutSignature>(s.layoutSignatures) : std::span<const LayoutSignature>{},
				s.rowsSignature ? s.rowsSignature->GetHandle() : rhi::CommandSignatureHandle{}, instanceWord ? 0u : IndirectDrawPrefix(), resource.GetHandle(), ref,
				static_cast<std::byte*>(mapped), capacity, &a_slot.drawCursor };
		}
	}
}

namespace SceneRenderer::Direct
{
	using namespace detail;

	namespace
	{
		/** @brief Render thread, when the commit adopts the run. Its recordable latch now counts the views its recording waits for. */
		void ArmRecordable(SiteRun& a_run)
		{
			for (auto* view : a_run.views) {
				if (a_run.marksOnly && !view->focusMark)
					continue;
				// Culled for its stamps alone when nothing refracts this frame.
				if (view == a_run.refractionView && !a_run.refraction)
					continue;
				a_run.recordable->Expect(1);
				view->drawable->Then([latch = a_run.recordable] { latch->Arrive(); });
			}
			a_run.recordable->Arrive();
		}
	}

	void detail::WhenSiteRecordable(Site a_site, const org::RunRef& a_run, std::function<void()> a_ready)
	{
		if (const auto adopted = S().siteRuns.Find(a_run); adopted && adopted->run->site == a_site)
			adopted->run->recordable->Then(std::move(a_ready));
		else
			a_ready();
	}

	void AdoptSiteRun()
	{
		auto& s = S();
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		SiteRun* const run = s.pending && s.pending->slot->ownsEpochs ? s.pending : std::exchange(s.handedOff, nullptr);
		const org::RunRef key = host->CurrentRun();
		// A published copy's run is the same at every submission, so a commit without a run clears its entry.
		if (!run) {
			s.siteRuns.DropRun(key);
			return;
		}
		ArmRecordable(*run);
		s.siteRuns.Store(key, std::make_shared<const AdoptedRun>(AdoptedRun{ run }));
	}

	const ViewBatchSet* ForwardBatches()
	{
		const auto* slot = S().current;
		return slot ? slot->set.get() : nullptr;
	}

	void ForwardHandOffCancel()
	{
		if (auto* slot = S().current)
			slot->refractionBegun = false;
		S().handedOff = nullptr;
	}

	namespace
	{
		/** @brief The render thread's CPU time since the last frame start, for Tracy and the [CPU] report line. */
		struct ThreadBusy
		{
			DWORD thread = 0;  // 0 before the first frame
			std::int64_t renderCycles = 0;
			Clock::time_point last{};

			/** @brief In microseconds. Zero on the first frame of a thread. */
			void Sample(double& a_renderUs, double& a_wallUs)
			{
				a_renderUs = a_wallUs = 0.0;
				const auto now = Clock::now();
				const DWORD current = GetCurrentThreadId();
				const bool first = std::exchange(thread, current) != current;
				const auto cycles = Util::ThreadCycles();
				if (!first) {
					a_renderUs = Util::CyclesToMs(cycles - renderCycles) * 1e3;
					a_wallUs = std::chrono::duration<double, std::micro>(now - last).count();
				}
				renderCycles = cycles;
				last = now;
			}
		};
	}

	void FrameStart(std::shared_ptr<const ViewBatchSet> a_set)
	{
		DCLF_ZONE("CS.DCLF.Cpu.FrameStart");
		auto& s = S();
		static ThreadBusy busy;
		double renderUs = 0.0, wallUs = 0.0;
		busy.Sample(renderUs, wallUs);
		TracyPlot("CS.DCLF.Busy.Render", renderUs);
		if (s.wasCpu && wallUs > 0.0) {
			s.window.renderBusyUs += renderUs;
			s.window.wallUs += wallUs;
		}
		// A frame that did not reach EndFrame.
		if (auto* left = std::exchange(s.current, nullptr))
			CloseSlot(*left);
		ReleaseCompletedSlots();
		auto* host = RenderGraphRuntime::Get().Host();
		const bool cpu = host && Draws::CpuFrame();
		s.wasCpu = cpu;
		if (!cpu && (!host || !a_set || !a_set->forwardOnly))
			a_set = nullptr;
		if (cpu || a_set) {
			s.device = host->Device();
			auto& slot = TakeSlot();
			slot.used = true;
			slot.ownsEpochs = cpu;
			slot.set = a_set;
			slot.sceneFrame = Scene::FrameView::Get().SceneStep();
			slot.colourGate.store(2, std::memory_order_relaxed);
			if (cpu)
				EnsureDrawBuffer(slot);
			s.current = &slot;
		}
		// These must run in this order, before FrameValues::Kick.
		FrameValues::Get().SetViewBatches(a_set, s.current ? NewForwardRows(*s.current) : nullptr);
		Draws::PublishViewBatches(a_set.get());
		KickCpuFrameState(std::move(a_set), !cpu);
	}

	const ViewBatchSet* FrameBatches()
	{
		const auto* slot = S().current;
		return slot && slot->ownsEpochs ? slot->set.get() : nullptr;
	}

	void EndFrame()
	{
		DCLF_ZONE("CS.DCLF.Cpu.EndFrame");
		auto& s = S();
		if (auto* slot = std::exchange(s.current, nullptr)) {
			CloseSlot(*slot);
			++s.window.frames;
			return;
		}
		// A frame without DCLF's work, such as the main menu's. The world's last slots would keep their scene until the next frame start,
		// so the finished ones are let go here.
		ReleaseCompletedSlots();
		s.lastDrawn = {};
	}

	bool ExecuteEpoch(RenderGraphRuntime::Segment a_segment, const std::function<void()>& a_body, std::shared_ptr<const void> a_owner)
	{
		auto& s = S();
		auto& values = FrameValues::Get();
		const bool scatterTakenBefore = values.ScatterTaken();
		s.pending = nullptr;
		const bool submitted = RenderGraphRuntime::Get().ExecuteEpoch(a_segment, [&](org::RenderGraph&) {
			a_body();
			AdoptSiteRun(); }, std::move(a_owner));
		// A submitted run's late pass may still read it.
		if (auto* run = std::exchange(s.pending, nullptr); run && !submitted)
			run->valid = false;
		// An unsubmitted epoch never ran the scatter it took. A later epoch of the frame takes it.
		if (!submitted && !scatterTakenBefore)
			values.ReturnScatter();
		return submitted;
	}

	namespace
	{
		/** @brief Render thread. The focus targets that are roots of the scene. Reads no engine state. */
		std::uint32_t FocusMarkRoots(std::array<std::uint32_t, Api::ShadowFocusTargets::kMax>& a_roots)
		{
			Api::ShadowFocusTargets targets;
			Api::SampleFocusTargets(targets);
			if (!targets.count)
				return 0;
			const auto roots = Extensions::RootListOf(Scene::FrameView::Get().GetTables());
			std::uint32_t found = 0;
			for (std::uint32_t i = 0; i < targets.count; ++i) {
				a_roots[i] = targets.targets[i] ? roots.Find(targets.targets[i]) : kNoFadeRoot;
				found += a_roots[i] != kNoFadeRoot ? 1u : 0u;
			}
			return found ? targets.count : 0u;
		}

		/**
		 * @brief The cull frame a GPU-driven frame's marks cull with. The newest one serves when it belongs to a_set. After the set changes
		 * (a menu closes, a load ends, objects are attached) it is often still the old set's: its root words may describe another scene, and its
		 * frame values never wrote this set's live spheres, so the cull would drop movers as hidden. The marks then take a PlainCullFrame. If
		 * its spheres are unknown they keep a ticket's hidden rows, which only sends their pixels to the target's own focus map. Without marks
		 * the targets would lose their focus shading for the frame.
		 */
		std::shared_ptr<const CullFrame> MarkCullFrame(std::shared_ptr<const CullFrame> a_frame, const std::shared_ptr<const ViewBatchSet>& a_set)
		{
			if (!a_set || (a_frame && a_frame->set == a_set))
				return a_frame;
			auto plain = PlainCullFrame(a_set);
			if (a_frame) {
				plain->sceneFrame = a_frame->sceneFrame;
				plain->stamp = a_frame->stamp;
				plain->previousStamp = a_frame->previousStamp;
			}
			return plain;
		}

		/**
		 * @brief Adds a focus mark view per focus target to a depth run: only the target's members of the main list, stamping nothing. No
		 * frustum test, since the cull frame may be the last frame's. Target i's view sets stencil i + 1. Returns the views added.
		 */
		std::uint32_t AddFocusMarkViews(FrameSlot& a_slot, SiteRun& a_run, const Draws::BuildDrawsLatch& a_latch,
			const std::array<std::uint32_t, Api::ShadowFocusTargets::kMax>& a_roots, std::uint32_t a_count)
		{
			std::uint32_t added = 0;
			for (std::uint32_t i = 0; i < a_count; ++i) {
				if (a_roots[i] == kNoFadeRoot)
					continue;
				CullView view = CullViewOfLatch(ViewType::Main, 0, a_latch);
				view.frustumCull = false;
				view.focusRoot = a_roots[i] + 1;
				view.focusMark = true;
				view.noStamp = true;
				NewView(a_slot, a_run, ViewType::Main, view, true).focusMark = i + 1;
				++added;
			}
			return added;
		}
	}

	void DepthCommitted(const MainCommitInputs& a_inputs)
	{
		DCLF_ZONE("CS.DCLF.Cpu.DepthCommitted");
		auto& s = S();
		auto* slot = s.current;
		if (!slot || !slot->set || !a_inputs.shape || !a_inputs.resources || !a_inputs.latch)
			return;
		TakePoolFirsts(*slot, a_inputs.resources->pool.get());
		std::array<std::uint32_t, Api::ShadowFocusTargets::kMax> markRoots{};
		const std::uint32_t markTargets = FocusMarkRoots(markRoots);
		// A GPU-driven frame has no depth site. First person's forward part and the focus marks are culled with this commit, and the depth
		// epoch's late pass draws the marks (core.z.focus-marks).
		if (!slot->ownsEpochs) {
			if (!slot->viewState && !markTargets)
				return;
			auto& run = NewRun(*slot, Site::Depth, a_inputs);
			// So the late pass waits for nothing else of the run.
			run.marksOnly = true;
			AttachHostedViews(*slot, run);
			// The marks take the newest cull frame, often the last frame's: this frame's is published on the pool, sometimes after this commit,
			// and the late pass must not wait for it. It only feeds their hidden rows and LOD levels.
			const auto frame = MarkCullFrame(LatestCullFrame(), slot->set);
			const bool markFrame = frame && a_inputs.resources->pool;
			const std::uint32_t marks = markFrame ? AddFocusMarkViews(*slot, run, *a_inputs.latch, markRoots, markTargets) : 0u;
			CullWithFrame(*slot, run);
			if (markTargets) {
				++s.window.focusMarkFrames;
				s.window.focusMarkViews += marks;
			}
			if (marks) {
				DispatchSiteCulls(*slot, [slot, run = &run, frame] {
					for (auto* view : run->views)
						if (view->focusMark)
							DispatchCulls(*slot, *run, *view, frame);
				});
				// The late pass exists only with the index pool (FocusMarksSite), required above. A run handed to no pass would stay handed off.
				HandOffRunNow(run);
			} else if (markTargets) {
				++s.window.focusMarksSkipped;
			}
			return;
		}
		auto& run = NewRun(*slot, Site::Depth, a_inputs);
		AttachHostedViews(*slot, run);
		auto& main = NewView(*slot, run, ViewType::Main, CullViewOfLatch(ViewType::Main, 0, *a_inputs.latch), true);
		run.main = &main;
		if (const std::uint32_t marks = AddFocusMarkViews(*slot, run, *a_inputs.latch, markRoots, markTargets)) {
			++s.window.focusMarkFrames;
			s.window.focusMarkViews += marks;
		}
		slot->mainDepthCount = main.list->size();
		slot->mainDepth = std::make_unique<std::atomic<const CulledBatch*>[]>(slot->mainDepthCount);
		slot->mainDepthPending.store(static_cast<std::uint32_t>(slot->mainDepthCount), std::memory_order_relaxed);
		slot->depthRan = true;
		if (!slot->mainDepthCount)
			ArriveColour(*slot);
		CullWithFrame(*slot, run);
		SetPending(run);
	}

	void ColourCommitted(const MainCommitInputs& a_inputs)
	{
		DCLF_ZONE("CS.DCLF.Cpu.ColourCommitted");
		auto& s = S();
		auto* slot = s.current;
		if (!slot || !slot->set || !a_inputs.shape || !a_inputs.resources || !a_inputs.latch)
			return;
		TakePoolFirsts(*slot, a_inputs.resources->pool.get());
		SiteRun* run = slot->ownsEpochs ? &NewRun(*slot, Site::Colour, a_inputs) : nullptr;
		const auto& latch = *a_inputs.latch;
		// Copied, because the culls outlive the latch.
		auto cascades = std::make_shared<const std::vector<Draws::GpuCascade>>(a_inputs.cascades.begin(), a_inputs.cascades.end());
		auto volumes = std::make_shared<const std::vector<Draws::GpuShadowVolume>>(a_inputs.volumes.begin(), a_inputs.volumes.end());
		auto strict = a_inputs.resources->scene ? FrameStrictGates(*a_inputs.resources->scene, slot->sceneFrame) : nullptr;
		const auto colourView = [&](ViewType a_type) {
			auto view = ColourCullView(a_type, latch, *cascades, *volumes);
			view.strict = strict.get();
			return view;
		};
		if (strict)
			slot->holds.push_back(strict);
		slot->holds.push_back(cascades);
		slot->holds.push_back(volumes);
		if (run) {
			auto& main = NewView(*slot, *run, ViewType::Main, colourView(ViewType::Main), false);
			main.colourWords = true;
			main.mainView = CullViewOfLatch(ViewType::Main, 0, latch);
			run->main = &main;
			if (!slot->set->List(ViewType::Decal).empty())
				run->decal = &NewView(*slot, *run, ViewType::Decal, colourView(ViewType::Decal), false);
		}
		// The forward epoch shares the colour shape. Its run is handed over at the forward trigger.
		auto& forward = NewRun(*slot, Site::Forward, a_inputs);
		forward.forward = &NewView(*slot, forward, ViewType::Forward, colourView(ViewType::Forward), false);
		forward.refractionView = &NewView(*slot, forward, ViewType::Refraction, colourView(ViewType::Refraction), false);
		ArmStage(*forward.forward, forward.bindings);
		ArmStage(*forward.refractionView, forward.refractionBindings);
		slot->forwardRun = &forward;
		// The water mask's and surface's sites. Each culls the water list on its own, since one may record while the other is still queued.
		std::array<SiteRun*, 2> water{};
		if (slot->ownsEpochs && !slot->set->List(ViewType::Water).empty())
			for (std::uint32_t r = 0; r < water.size(); ++r) {
				auto& waterRun = NewRun(*slot, r == 0 ? Site::WaterMask : Site::WaterSurface, a_inputs);
				auto view = colourView(ViewType::Water);
				view.noStamp = r != 0;
				waterRun.water = &NewView(*slot, waterRun, ViewType::Water, view, r == 0);
				water[r] = &waterRun;
			}
		slot->waterRuns = water;
		// Main colour waits for the depth site's batches and this frame's cull frame.
		if (run)
			slot->colourDispatch = [slot, run] { DispatchCulls(*slot, *run, *run->main, run->cullFrame); };
		OnCullFrame(*slot, [slot, run, forward = &forward, water](const std::shared_ptr<const CullFrame>& a_frame) {
			forward->cullFrame = a_frame;
			if (run)
				run->cullFrame = a_frame;
			for (auto* waterRun : water)
				if (waterRun)
					waterRun->cullFrame = a_frame;
			DispatchSiteCulls(*slot, [slot, run, forward, water, a_frame] {
				if (run && run->decal)
					DispatchCulls(*slot, *run, *run->decal, a_frame);
				DispatchCulls(*slot, *forward, *forward->forward, a_frame);
				DispatchCulls(*slot, *forward, *forward->refractionView, a_frame);
				for (auto* waterRun : water)
					if (waterRun)
						DispatchCulls(*slot, *waterRun, *waterRun->water, a_frame);
				if (run)
					ArriveColour(*slot);
			});
		});
		if (!run)
			return;
		// No depth site this frame.
		if (!slot->depthRan)
			ArriveColour(*slot);
		s.pending = run;
	}

	bool ForwardReached(bool a_refraction)
	{
		auto& s = S();
		auto* slot = s.current;
		auto* run = slot ? std::exchange(slot->forwardRun, nullptr) : nullptr;
		if (!run)
			return false;
		run->refraction = a_refraction;
		slot->refractionBegun = a_refraction;
		DCLF_ZONE("CS.DCLF.Cpu.ForwardHandOff");
		// The pool sorts the forward draws after their culls, and the recording waits for that.
		if (slot->ownsEpochs) {
			s.pending = run;
			return true;
		}
		return HandOffRun(*run);
	}

	bool RefractionBegun()
	{
		const auto* slot = S().current;
		return slot && slot->refractionBegun;
	}

	detail::SiteRun* TakeWaterRun(std::uint32_t a_range, bool a_alternate)
	{
		auto* slot = S().current;
		if (!slot || !slot->ownsEpochs || a_range >= slot->waterRuns.size())
			return nullptr;
		auto* run = std::exchange(slot->waterRuns[a_range], nullptr);
		if (!run)
			return nullptr;
		run->bindings.alternatePrograms = a_alternate;
		return run;
	}

	void WhenWaterRunRecordable(const detail::SiteRun& a_run, std::function<void()> a_ready)
	{
		a_run.water->drawable->Then(std::move(a_ready));
	}

	void RecordWaterDraws(detail::SiteRun* a_run, rhi::CommandList& a_list, std::span<const Attachment> a_colours, const Attachment& a_depth)
	{
		if (!a_run || a_colours.empty())
			return;
		const auto start = Clock::now();
		auto& slot = *a_run->slot;
		const auto batches = AwaitAll(*a_run, *a_run->water);
		if (std::ranges::any_of(batches, [](const CulledBatch* a_batch) { return a_batch->count != 0; })) {
			const bool mask = a_run->site == Site::WaterMask;
			RecordRangePass(a_list, SiteRendering(mask ? "DCLF direct water mask" : "DCLF direct water surface", a_colours, a_depth, MainArea(*a_run)), [&] {
				RecordContext context{ a_list, *slot.set, ViewType::Water, a_run->site, mask, a_run->bindings, slot.counters };
				if (BeginList(context))
					for (const auto* batch : batches)
						if (batch->count)
							RecordBatch(context, *batch);
			});
		}
		Add(slot.counters.recordUs[static_cast<std::size_t>(a_run->site)], MicrosecondsSince(start));
	}

	WindowCounters TakeWindowCounters()
	{
		return std::exchange(S().window, {});
	}

	const std::array<std::uint32_t, kViewTypes>& LastDrawn()
	{
		return S().lastDrawn;
	}

	namespace
	{
		Snapshot::Holders::Count SlotsHeld()
		{
			Snapshot::Holders::Count count;
			const auto& s = S();
			for (const auto& slot : s.slots)
				if (slot->used && slot->set)
					count.oldest = count.items++ ? std::min<std::uint64_t>(count.oldest, slot->sceneFrame) : slot->sceneFrame;
			return count;
		}

		[[maybe_unused]] const bool g_slotHolders = Snapshot::Holders::Register({ .name = "DCLF.Direct.FrameSlots", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::Render, .count = &SlotsHeld, .watch = true, .holds = "a CPU pipeline or forward slot's frame, until its GPU work and pool jobs are done: its view batches, draws and tables (oldest: its scene frame)" });
	}
}
