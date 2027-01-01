// The CPU-driven pipeline's view sites: the depth site's hosted view sets, and the first-person colour site.
//
// A set without a depth pass (the reflection) draws face by face into its target's slice, which is loaded because the engine's sky is
// there. A set with a depth pass (first person) draws into the main depth. Its colour epoch has two passes, with the membranes between
// them: the buckets into kMAIN and the motion vectors against kPOST_ZPREPASS_COPY, then the forward range back to front.

#include "SceneRenderer/Render/Direct/ViewSites.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Render/Direct/SiteFrame.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Revision/Shapes.h"
#include "Utils/Zones.h"

#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <Tracy/Tracy.hpp>
#include <algorithm>
#include <deque>
#include <memory>
#include <source_location>
#include <span>
#include <utility>
#include <vector>

namespace SceneRenderer::Direct::detail
{
	namespace
	{
		/** @brief Between two renderings of the same attachments. */
		void AttachmentBarrier(rhi::CommandList& a_list)
		{
			const auto stages = rhi::ResourceSyncState::RenderTarget | rhi::ResourceSyncState::DepthStencil;
			const auto access = rhi::ResourceAccessType::RenderTarget | rhi::ResourceAccessType::DepthReadWrite;
			const rhi::GlobalBarrier barrier{ stages, stages, access, access };
			a_list.Barriers({ {}, {}, { &barrier, 1 } });
		}

		// kMAIN and the motion vectors.
		constexpr std::uint32_t kFirstPersonTargets = 2;

		/** @brief A view set's own viewport, which starts at the near plane. */
		Area ViewArea(const Draws::ViewFrame& a_shape)
		{
			return { .width = a_shape.width, .height = a_shape.height, .maxDepth = a_shape.depthRange };
		}

		struct HostedFace
		{
			CullView view;                        // its viewIndex is the face
			RecordBindings bindings, refraction;  // refraction: first person's
			SiteView* site = nullptr;
		};

		/** @brief A hosted view of a frame. Its pipelines and face views are set once attached. */
		struct HostedView
		{
			ViewType type = ViewType::ViewSetFirst;
			bool depthPass = false;  // drawn into the main targets, as first person is, not face by face
			std::shared_ptr<const Draws::ViewFrame> shape;
			std::shared_ptr<Draws::ViewResources> resources;
			std::vector<HostedFaceDraw> families;
			std::shared_ptr<const void> keep;
			std::deque<HostedFace> faces;  // never moved, since a SiteView names its bindings by address
			std::shared_ptr<const IndirectState> pipelines;
			bool refractionTarget = false;  // the main resources have the refraction normals
			bool valid = false;
		};

		/** @brief Render thread. The hosted views not attached yet, and first person's once it is. */
		struct ViewFrameState
		{
			std::vector<std::shared_ptr<HostedView>> pending;
			std::shared_ptr<HostedView> firstPerson;
		};

		using HostedRun = std::vector<std::shared_ptr<HostedView>>;

		struct FirstPersonRun
		{
			std::shared_ptr<HostedView> view;
			RecordBindings colour, forward, refraction;
			bool drawsRefraction = false, clearsRefraction = false;
		};

		ViewFrameState& FrameStateOf(FrameSlot& a_slot)
		{
			if (!a_slot.viewState)
				a_slot.viewState = std::make_shared<ViewFrameState>();
			return *static_cast<ViewFrameState*>(a_slot.viewState.get());
		}

		/** @brief A view's lane pipelines as its shape has them. A slot the map sends to no bucket, or to one without capacity, gets none. */
		std::shared_ptr<const IndirectState> ViewPipelines(const Draws::ViewFrame& a_shape, const ViewBuckets& a_buckets)
		{
			auto state = std::make_shared<IndirectState>(a_shape.indirect);
			std::uint32_t sets = 0;
			for (const std::uint32_t set : a_buckets.pipeline)
				sets = std::max(sets, set + 1);
			state->zGroups.assign(sets, ~0u);
			state->zPipelines.clear();
			state->zAlphaTested.clear();
			state->plainColour.assign(sets, rhi::PipelineHandle{});
			const std::size_t mapped = a_shape.map ? a_shape.map->size() : 0;
			for (std::size_t b = 0; b < a_buckets.pipeline.size(); ++b) {
				const std::uint32_t set = a_buckets.pipeline[b];
				const std::uint32_t slot = b < a_buckets.pipelineSlot.size() ? a_buckets.pipelineSlot[b] : ~0u;
				const std::uint32_t bucket = slot < mapped ? (*a_shape.map)[slot] : ~0u;
				if (bucket >= a_shape.buckets.size() || !a_shape.buckets[bucket].capacity)
					continue;
				state->zGroups[set] = static_cast<std::uint32_t>(state->zPipelines.size());
				state->zPipelines.push_back(a_shape.buckets[bucket].depth);
				state->plainColour[set] = a_shape.buckets[bucket].colour;
			}
			return state;
		}

		/** @brief Render thread. */
		void PrepareHostedView(FrameSlot& a_slot, SiteRun& a_depth, HostedView& a_view)
		{
			const auto& shape = *a_view.shape;
			const bool faces = !a_view.depthPass;
			a_view.pipelines = ViewPipelines(shape, a_slot.set->buckets[static_cast<std::size_t>(a_view.type)]);
			a_view.refractionTarget = static_cast<bool>(a_depth.resources->refractionNormals);
			a_view.valid = a_depth.valid && shape.indirect.valid && shape.width && shape.height &&
			               (faces || a_depth.resources->targetCount >= kFirstPersonTargets);
			for (auto& face : a_view.faces) {
				auto& b = face.bindings;
				b = a_depth.bindings;
				b.resourceHeap = shape.resourceHeap;
				b.samplerHeap = shape.samplerHeap;
				b.main = a_view.pipelines.get();
				b.families = {};
				b.sortRows = {};
				b.offsetDepth = false;
				if (face.view.viewIndex < shape.push.size()) {
					b.framePush = shape.push[face.view.viewIndex];
					if (std::shared_ptr<const void> table; Draws::HeldFrameWords(b.framePush, a_view.resources->frameBlocks.get(), table), table)
						a_slot.holds.push_back(std::move(table));
				}
				if (!faces) {
					// The refraction stage takes only the camera from the view's block.
					face.refraction = a_depth.refractionBindings;
					auto* perFrame = face.refraction.shadowPush.data() + kShadowPushPerFrame;
					if (::RenderGraph::Backend::IsD3D12()) {
						const auto ref = RenderGraph::MakeBufferRef(S().device, a_view.resources->blocks->GetAPIResource().GetHandle(), 0, std::source_location::current());
						perFrame[0] = ref.viewSlot;
						perFrame[1] = ref.byteOffset;
					} else {
						perFrame[0] = static_cast<std::uint32_t>(a_view.resources->blocksAddress);
						perFrame[1] = static_cast<std::uint32_t>(a_view.resources->blocksAddress >> 32);
					}
				}
				auto& site = NewView(a_slot, a_depth, a_view.type, face.view, !faces);
				site.bindings = &b;
				face.site = &site;
			}
		}

		/** @brief A face's tree LOD, in its own rendering after the face's draws. */
		void RecordFaceFamilies(rhi::CommandList& a_list, SiteRun& a_run, const HostedView& a_view, const HostedFace& a_face, rhi::PassBeginInfo a_begin)
		{
			static const std::shared_ptr<const void> kNothing;  // the face's pipeline is the shape's
			const auto drawn = [&](const HostedFaceDraw& a_draw) { return a_draw.face == a_face.view.viewIndex && a_draw.list.valid() && a_draw.pipeline.valid(); };
			if (std::none_of(a_view.families.begin(), a_view.families.end(), drawn))
				return;
			auto& slot = *a_run.slot;
			AttachmentBarrier(a_list);
			a_list.BeginPass(a_begin);
			RecordContext context{ a_list, *slot.set, a_view.type, a_run.site, false, a_face.bindings, slot.counters };
			if (BeginList(context))
				for (const auto& draw : a_view.families)
					if (drawn(draw) && draw.family < Extensions::kDrawFamilies)
						if (const auto& faces = Extensions::DrawFamilies()[draw.family].faces; faces.record)
							faces.record({ a_list, Api::DrawFamilyPass::Face, kNothing, draw.row, draw.list, draw.pipeline, draw.signature });
			a_list.EndPass();
		}

		void RecordFaces(rhi::CommandList& a_list, SiteRun& a_run, HostedView& a_view, const SiteTargets& a_targets)
		{
			const auto targets = std::ranges::find(a_targets.faces, a_view.type, &FaceTargets<Attachment>::type);
			if (targets == a_targets.faces.end())
				::RenderGraph::Fatal("Drawcall Limit Fix", "the depth site has a hosted view whose faces its pass does not declare");
			for (auto& face : a_view.faces) {
				if (face.view.viewIndex >= targets->colours.size() || !face.site)
					continue;
				// Every face clears the shared depth, so the previous face's writes must finish first.
				AttachmentBarrier(a_list);
				SiteRendering pass("DCLF direct view face", { &targets->colours[face.view.viewIndex], 1 }, targets->depth, ViewArea(*a_view.shape));
				pass.ClearDepth();
				// The faces have no use for stencil.
				pass.depth.stencilLoad = rhi::LoadOp::DontCare;
				pass.depth.stencilStore = rhi::StoreOp::DontCare;
				RecordViewPass(a_list, a_run, *face.site, pass.begin, face.bindings);
				pass.depth.depthLoad = rhi::LoadOp::Load;
				pass.begin.debugName = "DCLF direct view face trees";
				RecordFaceFamilies(a_list, a_run, a_view, face, pass.begin);
			}
		}

		void RecordFirstPersonDepth(rhi::CommandList& a_list, SiteRun& a_run, HostedView& a_view, const SiteTargets& a_targets)
		{
			if (a_view.faces.empty() || !a_view.faces.front().site)
				return;
			auto& face = a_view.faces.front();
			AttachmentBarrier(a_list);
			const SiteRendering pass("DCLF direct first-person depth", {}, a_targets.depth, ViewArea(*a_view.shape));
			RecordViewPass(a_list, a_run, *face.site, pass.begin, face.bindings);
		}
	}

	void AttachHostedViews(FrameSlot& a_slot, SiteRun& a_depth)
	{
		if (!a_slot.viewState || !a_slot.set)
			return;
		auto& frame = FrameStateOf(a_slot);
		if (frame.pending.empty())
			return;
		auto run = std::make_shared<HostedRun>();
		for (auto& view : std::exchange(frame.pending, {})) {
			PrepareHostedView(a_slot, a_depth, *view);
			if (view->depthPass)
				frame.firstPerson = view;
			run->push_back(std::move(view));
		}
		a_depth.state = std::move(run);
	}

	void RecordHostedDepthViews(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets)
	{
		const auto* run = static_cast<const HostedRun*>(a_run.state.get());
		if (!run)
			return;
		for (const auto& view : *run) {
			if (!view->valid)
				continue;
			if (!view->depthPass)
				RecordFaces(a_list, a_run, *view, a_targets);
			else
				RecordFirstPersonDepth(a_list, a_run, *view, a_targets);
		}
	}

	namespace
	{
		/** @brief Over the world's normals or, where it drew none, over cleared ones. */
		void RecordFirstPersonRefraction(rhi::CommandList& a_list, FrameSlot& a_slot, FirstPersonRun& a_run, const SiteTargets& a_targets,
			std::span<const CulledBatch* const> a_batches)
		{
			const auto& shape = *a_run.view->shape;
			// The engine is back at the world's depth range before these draws.
			BeginRefractionNormals(a_list, a_targets.colours[Draws::kForwardTargets], a_targets.depth, { .width = shape.width, .height = shape.height }, a_run.clearsRefraction,
				"DCLF direct first-person refraction normals");
			TakeSortRows(a_slot, a_run.refraction);
			RecordContext context{ a_list, *a_slot.set, ViewType::Refraction, Site::FirstPerson, false, a_run.refraction, a_slot.counters };
			if (BeginList(context))
				RecordForward(context, SortForward(*a_slot.set, a_run.refraction, a_batches, kLaneForward | kLaneRefraction, kLaneForward | kLaneRefraction));
			a_list.EndPass();
		}
	}

	void RecordFirstPersonSite(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets, SitePart a_part)
	{
		auto* run = static_cast<FirstPersonRun*>(a_run.state.get());
		if (!run || !run->view || !run->view->valid)
			return;
		auto& slot = *a_run.slot;
		const auto& view = *run->view;
		const auto& shape = *view.shape;
		const bool forwardPart = a_part == SitePart::Forward;
		// In a GPU-driven frame the lanes are the forward part, so the graph's lists say nothing of it.
		const bool noForward = forwardPart && slot.ownsEpochs && !shape.forward;
		if (noForward && !run->drawsRefraction)
			return;
		// The depth site's recording already drained these.
		const auto batches = AwaitAll(a_run, *view.faces.front().site);
		if (noForward)
			return RecordFirstPersonRefraction(a_list, slot, *run, a_targets, batches);
		// The forward part's colours end with the refraction normals.
		const auto colours = std::span<const Attachment>(a_targets.colours).first(forwardPart ? Draws::kForwardTargets : kFirstPersonTargets);
		AttachmentBarrier(a_list);
		a_list.BeginPass(SiteRendering(forwardPart ? "DCLF direct first-person forward" : "DCLF direct first person", colours, a_targets.depth, ViewArea(shape)).begin);
		if (forwardPart) {
			// Farthest first.
			TakeSortRows(slot, run->forward);
			RecordContext context{ a_list, *slot.set, run->view->type, Site::FirstPerson, false, run->forward, slot.counters };
			if (BeginList(context))
				RecordForward(context, SortForward(*slot.set, run->forward, batches, kLaneForward | kLaneRefraction, kLaneForward));
		} else {
			RecordContext context{ a_list, *slot.set, run->view->type, Site::FirstPerson, false, run->colour, slot.counters };
			context.mainTargets = false;  // kMAIN and the motion vectors only
			if (BeginList(context))
				for (const auto* batch : batches)
					if (batch->count)
						RecordBatch(context, *batch);
		}
		a_list.EndPass();
		if (forwardPart && run->drawsRefraction)
			RecordFirstPersonRefraction(a_list, slot, *run, a_targets, batches);
	}
}

namespace SceneRenderer::Direct
{
	using namespace detail;

	void HostedViewCommitted(const HostedViewCommit& a_commit)
	{
		DCLF_ZONE("CS.DCLF.Cpu.HostedViewCommitted");
		auto* slot = S().current;
		if (!slot || !slot->set || !a_commit.shape || !a_commit.resources || a_commit.faces.empty())
			return;
		auto view = std::make_shared<HostedView>();
		view->type = a_commit.type;
		view->depthPass = !DrawsOwnTarget(a_commit.type);
		view->shape = a_commit.shape;
		view->resources = a_commit.resources;
		view->families.assign(a_commit.families.begin(), a_commit.families.end());
		view->keep = a_commit.keep;
		for (const auto& cull : a_commit.faces) {
			auto& face = view->faces.emplace_back();
			face.view = cull;
		}
		FrameStateOf(*slot).pending.push_back(std::move(view));
	}

	bool FirstPersonColourReached()
	{
		auto& s = S();
		auto* slot = s.current;
		if (!slot || !slot->viewState || !slot->set)
			return false;
		auto view = std::exchange(FrameStateOf(*slot).firstPerson, nullptr);
		if (!view || !view->valid || view->faces.empty() || !view->faces.front().site)
			return false;
		const auto& face = view->faces.front();
		auto& run = NewBareRun(*slot, Site::FirstPerson);
		run.bindings.resourceHeap = face.bindings.resourceHeap;
		run.bindings.samplerHeap = face.bindings.samplerHeap;
		auto state = std::make_shared<FirstPersonRun>();
		state->view = view;
		state->colour = face.bindings;
		// The view was prepared at the depth commit, whose record has no colour textures. D3D12 binds those as a table, so take the colour
		// commit's.
		if (std::shared_ptr<const void> table; Draws::HeldFrameWords(state->colour.framePush, view->resources->frameBlocks.get(), table), table)
			slot->holds.push_back(std::move(table));
		state->forward = state->colour;
		state->forward.main = &view->shape->indirect;
		state->forward.viewProj = face.view.viewProj;
		state->refraction = face.refraction;
		state->refraction.main = &view->shape->indirect;
		state->refraction.viewProj = face.view.viewProj;
		state->drawsRefraction = view->refractionTarget && state->refraction.main->refraction.valid() &&
		                         std::ranges::any_of(slot->set->List(view->type), [](const ViewBatch& a_batch) {
									 return std::any_of(a_batch.flags, a_batch.flags + a_batch.count, [](std::uint32_t a_flags) { return (a_flags & kLaneRefraction) != 0; });
								 });
		if (state->drawsRefraction)
			state->clearsRefraction = !std::exchange(slot->refractionBegun, true);
		// The depth site's view, for the drawn counts and the late pass's drain.
		run.views.push_back(face.site);
		run.state = std::move(state);
		// A GPU-driven frame's graph draws the buckets, and the run is only the forward part.
		if (!slot->ownsEpochs)
			return HandOffRun(run);
		run.passesLeft = 2;
		SetPending(run);
		return true;
	}

	bool ViewSiteLive(std::uint32_t a_view)
	{
		return Extensions::ViewInCpuPipeline(Api::ViewSetAt(a_view));
	}

	bool DrawsOwnTarget(ViewType a_type)
	{
		return IsViewSetType(a_type) && Extensions::ViewInCpuPipeline(SetOfViewType(a_type)) && !Extensions::ViewEntryOf(SetOfViewType(a_type)).shape.OverMainView();
	}
}
