// The deferred ranges' draws: what the colour segment culled into a deferred range, drawn bucket by bucket in a later epoch that
// shares main.colour's shape. Each bucket is one plain indexed indirect draw with its own stencil reference.
// A range with several target sets has one pass per set, and one per set for its alternate programs if it has any. The epoch's commit
// stores which of them this frame draws, for its run, and every other pass skips at execution. The passes' lists are kept per skip
// answer, so nothing records per frame.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Passes/DeferredRanges.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Render/Revision/Epochs.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace SceneRenderer::Draws
{
	namespace
	{
		constexpr std::uint32_t kTargets = Api::kDeferredRangeTargets;

		/**
		 * @brief The target set each range draws in one run of a deferred epoch, and whether with its alternate programs. Stored by the
		 * epoch's commit.
		 */
		struct DeferredChoice
		{
			std::array<std::uint8_t, kDeferredRanges> variant{};
			std::array<bool, kDeferredRanges> alternate{};
		};

		/** @brief Render thread, inside the range's trigger. The target set a range draws this frame. */
		std::uint32_t VariantNow(const Extensions::DeferredRangeEntry& a_entry)
		{
			const auto& range = a_entry.contribution;
			return range.variant ? std::min(range.variant(), range.variants - 1) : 0u;
		}

		/** @brief Render thread, inside the range's trigger. Whether a range draws its alternate programs this frame. */
		bool AlternateNow(const Extensions::DeferredRangeEntry& a_entry)
		{
			return a_entry.contribution.alternate && a_entry.contribution.alternate();
		}

		/** @brief Each deferred epoch run's choice, by run. The passes recorded at execution read it on the host's thread. */
		const ::RenderGraph::RunSlots<DeferredChoice>& DeferredChoices()
		{
			static const ::RenderGraph::RunSlots<DeferredChoice> choices;
			return choices;
		}

		// A run whose choice was not found draws nothing of a range with several sets. Counted for the report, logged once.
		std::atomic<std::uint64_t> deferredRunsWithoutChoice{ 0 };

		struct DeferredBindings
		{
			std::array<org::DeclaredViewToken, kTargets> targets{};
			org::DeclaredViewToken depth;
			org::ResourceBindingToken sequences, classCounts, pool;
		};

		struct DeferredPrepared
		{
			std::shared_ptr<const PassFrame> frame;
			std::array<std::uint32_t, kFramePushWords> framePushWords{};
			std::uint32_t range = 0, variant = 0, targetCount = 0;
			bool alternate = false;  // draws the buckets' alternate pipelines
			bool chosen = false;     // the range has several passes, so a run draws only the one its commit chose
			const char* name = nullptr;
		};

		/** @brief One deferred range's draws into the client's targets, testing and writing the main depth and stencil. */
		class DeferredRangePass final : public org::TypedRenderGraphPass<DeferredRangePass, DeferredPrepared, DeferredBindings>
		{
		public:
			DeferredRangePass(std::shared_ptr<Resources> a_resources, RenderGraphRuntime::Segment a_segment, RenderGraphRuntime::Segment a_shape, std::uint32_t a_range,
				std::uint32_t a_variant, bool a_alternate, bool a_chosen, std::vector<FrameAnchors::Texture> a_targets) :
				resources(std::move(a_resources)),
				segment(a_segment), shape(a_shape), range(a_range), variant(a_variant), alternate(a_alternate), chosen(a_chosen), targets(std::move(a_targets))
			{}

			DeferredBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const std::span<const org::SrvView> noViews{};  // Device-address reads need ordering, not a descriptor.
				DeferredBindings bindings{};
				for (std::size_t i = 0; i < targets.size(); ++i)
					bindings.targets[i] = a_builder.RenderTarget(targets[i]).View();
				bindings.depth = a_builder.DepthReadWrite(resources->nativeDepth).View();
				bindings.sequences = a_builder.IndirectArguments(*resources->sequences).Resource();
				a_builder.ShaderResource(*resources->sequences, noViews);
				bindings.classCounts = a_builder.IndirectArguments(*resources->classCounts).Resource();
				bindings.pool = a_builder.IndexBuffer(*resources->pool->indices);
				if (resources->scene->vertexStream)
					a_builder.ShaderResource(*resources->scene->vertexStream, noViews);
				DeclareFrameBuffers(a_builder, *resources);
				a_builder.ShaderResource(resources->frameConstants, noViews);  // the frame record's slots, by address
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>& a_out) const
			{
				a_out.push_back(static_cast<std::uint64_t>(segment));
				a_out.push_back(range);
				a_out.push_back(variant);
				a_out.push_back(alternate);
			}

			DeferredPrepared Prepare(const DeferredBindings&, const org::PassPrepareContext& a_preparation) const
			{
				DeferredPrepared prepared{};
				auto frame = CurrentFrame(a_preparation, shape);
				// Without buckets the pass records nothing, so a range with no members costs only its declarations.
				if (!frame || !frame->indirect.valid || !DeferredRangeDrawn(*frame, range))
					return prepared;
				prepared.framePushWords = MainFramePushWords(resources->frameConstantsAddress, resources->frameConstantsRef, resources->frameBlocks.get());
				prepared.range = range;
				prepared.variant = variant;
				prepared.alternate = alternate;
				prepared.chosen = chosen;
				prepared.targetCount = static_cast<std::uint32_t>(targets.size());
				prepared.name = Extensions::DeferredRanges()[range].colourRange.c_str();
				prepared.frame = std::move(frame);
				return prepared;
			}

			// The commands depend on the run only through the answer below, so a kept late batch keeps its list while it holds.
			static constexpr bool kRecordKeyedBySkip = true;
			// A late recording worker may record it: Record reads only its run, bindings and frame data.
			static constexpr bool kRecordOnWorker = true;

			/** @brief Asked only when the pass records at execution, which a range with several passes does. */
			static bool SkipsAtExecution(const DeferredBindings&, const DeferredPrepared& a_prepared, const org::PassRecordContext& a_recording)
			{
				if (!a_prepared.frame)
					return true;
				if (!a_prepared.chosen)
					return false;
				const auto choice = DeferredChoices().Find(a_recording.Run());
				if (!choice) {
					if (deferredRunsWithoutChoice.fetch_add(1, std::memory_order_relaxed) == 0)
						logger::error("[DCLF] deferred range {}: a run has no target set chosen by its commit; it draws nothing <- DEFERRED TARGETS", a_prepared.name);
					return true;
				}
				return choice->variant[a_prepared.range] != a_prepared.variant || choice->alternate[a_prepared.range] != a_prepared.alternate;
			}

			static void Record(const DeferredBindings& a_bindings, const DeferredPrepared& a_prepared, org::PassRecordContext& a_recording)
			{
				if (!a_prepared.frame)
					return;
				const auto& frame = *a_prepared.frame;
				auto& commands = a_recording.Commands();
				commands.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
				auto colours = LoadedColours(a_recording, a_bindings.targets, a_prepared.targetCount);
				auto depth = LoadedDepth(a_recording, a_bindings.depth);
				rhi::PassBeginInfo begin{};
				begin.width = frame.width;
				begin.height = frame.height;
				begin.minDepth = frame.minDepth;
				begin.maxDepth = frame.maxDepth;
				begin.colors = { colours.data(), a_prepared.targetCount };
				begin.depth = &depth;
				begin.debugName = a_prepared.name;
				commands.BeginPass(begin);
				commands.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
				// The plain draws' layout and frame push data, as the colour pass's plain buckets have.
				commands.BindLayout(frame.indirect.zLayout);
				commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kFramePushWords, a_prepared.framePushWords.data());
				commands.SetIndexBuffer(rhi::IndexBufferView{ a_recording.Resolve(a_bindings.pool).GetHandle(), 0, 0, rhi::Format::R16_UInt });
				const auto sequences = a_recording.Resolve(a_bindings.sequences).GetHandle();
				const RenderGraph::BufferRef sequencesRef = RecordingBufferRef(a_recording, a_bindings.sequences);
				const auto counts = a_recording.Resolve(a_bindings.classCounts).GetHandle();
				// The buckets come ordered by stencil reference, so the reference is set once per run of equal ones.
				std::uint32_t reference = ~0u;
				for (const auto& call : frame.deferred[a_prepared.range]) {
					if (call.stencilRef != reference) {
						reference = call.stencilRef;
						commands.SetStencilRef(reference);
					}
					RecordBucketDraw(commands, frame.indirect.zDrawSignature, sequences, sequencesRef, call.first, a_prepared.alternate ? call.alternate : call.pipeline, counts, call.countWord, call.capacity);
				}
				commands.EndPass();
				// A list's reference starts at 0, and later passes on this list expect that.
				commands.SetStencilRef(0);
			}

		private:
			std::shared_ptr<Resources> resources;
			RenderGraphRuntime::Segment segment;
			RenderGraphRuntime::Segment shape;
			std::uint32_t range = 0;
			std::uint32_t variant = 0;
			bool alternate = false;
			bool chosen = false;
			std::vector<FrameAnchors::Texture> targets;
		};

		/** @brief Target set a_variant of a range, up to its first null target. */
		std::vector<FrameAnchors::Texture> DeferredTargetsOf(const Extensions::DeferredRangeEntry& a_entry, std::uint32_t a_variant)
		{
			std::vector<FrameAnchors::Texture> targets;
			for (std::uint32_t i = 0; i < kTargets; ++i) {
				auto target = a_entry.contribution.target(a_variant, i);
				if (!target)
					break;
				targets.push_back(std::move(target));
			}
			return targets;
		}

		/** @brief Whether every target set has set 0's count. The pipelines check the formats on the render thread. */
		bool DeferredSetCountsMatch(const std::vector<std::vector<FrameAnchors::Texture>>& a_sets)
		{
			return std::ranges::all_of(a_sets, [&](const auto& a_set) { return a_set.size() == a_sets.front().size(); });
		}

		/**
		 * @brief Range a_range's passes, one per target set, and as many again for its alternate programs. None while nobody registered it
		 * or the main resources lack what it draws with. Several passes need the epoch to record at execution, since a frame's pass is
		 * chosen at its commit.
		 */
		void EmitDeferredRange(const Api::PassContext& a_context, Api::PassOut& a_out, std::uint32_t a_range)
		{
			const auto& entry = Extensions::DeferredRanges()[a_range];
			if (!entry.taken || !a_context.main)
				return;
			const auto& resources = a_context.Main();
			if (!resources || !resources->pool || !resources->classCounts || !resources->sequences)
				return;
			// It draws what the colour commit culled, so its epoch records against the colour shape.
			const auto shape = a_context.ShapeSegment();
			if (shape != RenderGraphRuntime::Segment::MainOpaque) {
				logger::error("[DCLF] deferred range {} is scheduled in epoch {}, which does not share main.colour's shape; it is not drawn", entry.name, a_context.epochId);
				return;
			}
			const std::uint32_t variants = entry.contribution.variants;
			const std::uint32_t programs = entry.contribution.alternate ? 2 : 1;
			const bool chosen = variants * programs > 1;
			if (chosen && !RenderGraphRuntime::Get().RecordsAtExecution(a_context.epoch)) {
				logger::error("[DCLF] deferred range {} chooses its targets or programs by frame, but epoch {} does not record at execution; it is not drawn", entry.name, a_context.epochId);
				return;
			}
			std::vector<std::vector<FrameAnchors::Texture>> sets;
			for (std::uint32_t v = 0; v < variants; ++v)
				sets.push_back(DeferredTargetsOf(entry, v));
			if (sets.front().empty() || !DeferredSetCountsMatch(sets)) {
				logger::error("[DCLF] deferred range {}'s target sets are empty or differ in their counts; it is not drawn", entry.name);
				return;
			}
			for (std::uint32_t p = 0; p < programs; ++p)
				for (std::uint32_t v = 0; v < variants; ++v)
					a_out.Add(chosen ? fmt::format("cs.dclf.deferred-range{}.set{}{}", a_range, v, p ? ".alternate" : "") : fmt::format("cs.dclf.deferred-range{}", a_range),
						Api::PassKind::Render, std::make_shared<DeferredRangePass>(resources, a_context.segment, shape, a_range, v, p != 0, chosen, sets[v]), Api::PassQueue::Default,
						chosen);
		}

		void EmitDeferredRange0(const Api::PassContext& a_context, Api::PassOut& a_out) { EmitDeferredRange(a_context, a_out, 0); }
		void EmitDeferredRange1(const Api::PassContext& a_context, Api::PassOut& a_out) { EmitDeferredRange(a_context, a_out, 1); }
		bool DeferredRange0Present() { return Extensions::DeferredRanges()[0].taken; }
		bool DeferredRange1Present() { return Extensions::DeferredRanges()[1].taken; }

		constexpr Api::PassDef kDeferredRangePasses[] = {
			{ .key = "core.deferred-range0", .passName = "cs.dclf.deferred-range0", .kind = Api::PassKind::Render, .emit = &EmitDeferredRange0, .present = &DeferredRange0Present },
			{ .key = "core.deferred-range1", .passName = "cs.dclf.deferred-range1", .kind = Api::PassKind::Render, .emit = &EmitDeferredRange1, .present = &DeferredRange1Present },
		};
		static_assert(std::size(kDeferredRangePasses) == kDeferredRanges, "a pass per deferred range slot");

		bool NoDeferredBuckets(const PassFrame& a_shape)
		{
			for (std::uint32_t r = 0; r < kDeferredRanges; ++r)
				if (DeferredRangeDrawn(a_shape, r))
					return false;
			return true;
		}
	}

	struct GpuRange
	{
		std::shared_ptr<const PassFrame> frame;
		// The buffers' versions the colour recording resolved, held with the range.
		std::shared_ptr<const org::BufferVersion> sequences, classCounts, indices;
		std::array<std::uint32_t, kFramePushWords> framePushWords{};
		std::uint32_t range = 0;
		bool alternate = false;  // draws the buckets' alternate pipelines
		const char* name = nullptr;
	};

	namespace
	{
		/** @brief A range a CS stage draws, since the last report. The render thread's but recorded, which the recording thread counts. */
		struct GpuRangeStats
		{
			std::uint64_t reached = 0, taken = 0, noCommit = 0, noShape = 0, noOwners = 0, noBuffers = 0, empty = 0, unready = 0;
			std::atomic<std::uint64_t> recorded{ 0 };
		};
		std::array<GpuRangeStats, kDeferredRanges> gpuRangeStats;

		/**
		 * @brief The version of a_buffer the colour recording drew from: the one a_versions names, as a recording against them resolves it,
		 * else the current one.
		 */
		std::shared_ptr<const org::BufferVersion> RecordedVersion(const org::services::NamedVersions& a_versions, const Versioned& a_buffer)
		{
			if (!a_buffer)
				return nullptr;
			if (auto version = a_versions.Find(*a_buffer); version && version->buffer)
				return version;
			auto current = a_buffer->Current();
			return current && current->buffer ? current : nullptr;
		}
	}

	std::span<const Api::PassDef> DeferredRangePassDefs() { return kDeferredRangePasses; }

	std::shared_ptr<const GpuRange> TakeGpuRange(std::uint32_t a_range, std::uint32_t& a_variant, std::shared_ptr<const void>& a_owners)
	{
		a_variant = 0;
		a_owners.reset();
		if (a_range >= kDeferredRanges || !::RenderGraph::Frame::Recipes::WaterInDeferredStage() || AttachedGraphConditions().cpuPipeline)
			return nullptr;
		const auto& entry = Extensions::DeferredRanges()[a_range];
		if (!entry.taken)
			return nullptr;
		auto& stats = gpuRangeStats[a_range];
		++stats.reached;
		auto commit = IndirectDraws::Get().TakeColourCommit(a_range);
		switch (commit.missing) {
		case ColourCommit::Missing::None:
			break;
		case ColourCommit::Missing::NoCommit:
			++stats.noCommit;
			return nullptr;
		case ColourCommit::Missing::NoShape:
			++stats.noShape;
			return nullptr;
		case ColourCommit::Missing::NoOwners:
			++stats.noOwners;
			return nullptr;
		case ColourCommit::Missing::Empty:
			++stats.empty;
			return nullptr;
		}
		const auto& resources = *commit.resources;
		auto range = std::make_shared<GpuRange>();
		range->sequences = RecordedVersion(*commit.versions, resources.sequences);
		range->classCounts = RecordedVersion(*commit.versions, resources.classCounts);
		range->indices = resources.pool ? RecordedVersion(*commit.versions, resources.pool->indices) : nullptr;
		if (!range->sequences || !range->classCounts || !range->indices) {
			++stats.noBuffers;
			return nullptr;
		}
		range->framePushWords = MainFramePushWords(resources.frameConstantsAddress, resources.frameConstantsRef, resources.frameBlocks.get());
		range->range = a_range;
		range->alternate = AlternateNow(entry);
		range->name = entry.colourRange.c_str();
		range->frame = std::move(commit.shape);
		a_variant = VariantNow(entry);
		a_owners = std::move(commit.owners);
		++stats.taken;
		return range;
	}

	void RecordGpuRange(const GpuRange& a_range, rhi::CommandList& a_list, std::span<const Direct::WaterTarget> a_colours, const Direct::WaterTarget& a_depth)
	{
		if (!a_range.frame || a_colours.empty() || a_colours.size() > kTargets)
			return;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		const auto& frame = *a_range.frame;
		// The colour epoch wrote the buckets' arguments and counts, and this pass declares none of DCLF's buffers.
		auto full = rhi::FullMemoryBarrier();
		rhi::BarrierBatch barrier{};
		barrier.globals = { &full, 1u };
		a_list.Barriers(barrier);
		a_list.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
		std::array<rhi::ColorAttachment, kTargets> colours{};
		for (std::size_t i = 0; i < a_colours.size(); ++i) {
			colours[i].rtv = a_colours[i].view;
			colours[i].resource = a_colours[i].resource;
			colours[i].loadOp = rhi::LoadOp::Load;
			colours[i].storeOp = rhi::StoreOp::Store;
		}
		rhi::DepthAttachment depth{};
		depth.dsv = a_depth.view;
		depth.resource = a_depth.resource;
		depth.depthLoad = rhi::LoadOp::Load;
		depth.depthStore = rhi::StoreOp::Store;
		depth.stencilLoad = rhi::LoadOp::Load;
		depth.stencilStore = rhi::StoreOp::Store;
		rhi::PassBeginInfo begin{};
		begin.width = frame.width;
		begin.height = frame.height;
		begin.minDepth = frame.minDepth;
		begin.maxDepth = frame.maxDepth;
		begin.colors = { colours.data(), static_cast<std::uint32_t>(a_colours.size()) };
		begin.depth = &depth;
		begin.debugName = a_range.name;
		a_list.BeginPass(begin);
		a_list.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
		// The plain draws' layout and frame push data, as the colour pass's plain buckets have.
		a_list.BindLayout(frame.indirect.zLayout);
		a_list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kFramePushWords, a_range.framePushWords.data());
		a_list.SetIndexBuffer(rhi::IndexBufferView{ a_range.indices->buffer->GetAPIResource().GetHandle(), 0, 0, rhi::Format::R16_UInt });
		const auto sequences = a_range.sequences->buffer->GetAPIResource().GetHandle();
		const auto sequencesRef = ::RenderGraph::MakeBufferRef(org::host::Device(*host), sequences, 0, std::source_location::current());
		const auto counts = a_range.classCounts->buffer->GetAPIResource().GetHandle();
		// The buckets come ordered by stencil reference, so the reference is set once per run of equal ones.
		std::uint32_t reference = ~0u;
		for (const auto& call : frame.deferred[a_range.range]) {
			if (call.stencilRef != reference) {
				reference = call.stencilRef;
				a_list.SetStencilRef(reference);
			}
			RecordBucketDraw(a_list, frame.indirect.zDrawSignature, sequences, sequencesRef, call.first, a_range.alternate ? call.alternate : call.pipeline, counts, call.countWord, call.capacity);
		}
		a_list.EndPass();
		// A list's reference starts at 0, and later passes on this list expect that.
		a_list.SetStencilRef(0);
		gpuRangeStats[a_range.range].recorded.fetch_add(1, std::memory_order_relaxed);
	}

	bool GpuRangeHostsReady()
	{
		if (!::RenderGraph::Frame::Recipes::WaterInDeferredStage())
			return true;
		for (std::uint32_t r = 0; r < kDeferredRanges; ++r) {
			const auto& entry = Extensions::DeferredRanges()[r];
			if (!entry.taken || !entry.contribution.hostReady || entry.contribution.hostReady())
				continue;
			++gpuRangeStats[r].unready;
			static std::atomic<bool> logged{ false };
			if (!logged.exchange(true, std::memory_order_relaxed))
				logger::info("[DCLF] deferred range {}: the stage pass that draws it is not in the frame's graphs yet, so the frame claims no draws", entry.name);
			return false;
		}
		return true;
	}

	std::string TakeGpuRangeReport()
	{
		std::string text;
		if (!::RenderGraph::Frame::Recipes::WaterInDeferredStage())
			return text;
		for (std::uint32_t r = 0; r < kDeferredRanges; ++r) {
			const auto& entry = Extensions::DeferredRanges()[r];
			if (!entry.taken)
				continue;
			auto& f = gpuRangeStats[r];
			const auto recorded = f.recorded.exchange(0, std::memory_order_relaxed);
			const bool failed = f.noShape || f.noOwners || f.noBuffers;
			text += fmt::format("[DCLF] deferred range {} (drawn by its stage): reached {} batches, {} handed to the stage, {} recorded; not handed: {} without this frame's colour "
								"commit, {} with no bucket, {} without the colour shape, {} without owners, {} without the buffers{}; {} frames claimed nothing for want of its "
								"stage pass\n",
				entry.name, f.reached, f.taken, recorded, f.noCommit, f.empty, f.noShape, f.noOwners, f.noBuffers, failed ? " <- NO COLOUR PAYLOAD" : "", f.unready);
			f.reached = f.taken = f.noCommit = f.noShape = f.noOwners = f.noBuffers = f.empty = f.unready = 0;
		}
		return text;
	}

	bool SubmitDeferredEpoch(std::uint32_t a_epoch, std::uint32_t a_range)
	{
		if (a_epoch == kNoEpoch || EpochTraitsOf(a_epoch).dormant || a_range >= kDeferredRanges)
			return false;
		// The CPU-driven graph has no deferred range pass: the water family's anchor pass draws the range (TakeCpuRange).
		if (AttachedGraphConditions().cpuPipeline)
			return false;
		// This frame's target set and programs per range, read now inside the trigger. The commit stores it for the execution's run.
		DeferredChoice choice;
		for (std::uint32_t r = 0; r < kDeferredRanges; ++r) {
			const auto& entry = Extensions::DeferredRanges()[r];
			if (!entry.taken)
				continue;
			choice.variant[r] = static_cast<std::uint8_t>(VariantNow(entry));
			choice.alternate[r] = AlternateNow(entry);
		}
		const auto store = [](void* a_choice) {
			if (auto* host = RenderGraphRuntime::Get().Host())
				DeferredChoices().Store(org::host::CurrentRun(*host), std::make_shared<const DeferredChoice>(*static_cast<const DeferredChoice*>(a_choice)));
		};
		return IndirectDraws::Get().SubmitSharedEpoch(a_epoch, { .context = &choice, .empty = &NoDeferredBuckets, .commit = store }).submitted;
	}

	void* TakeCpuRange(std::uint32_t a_range, std::uint32_t& a_variant)
	{
		a_variant = 0;
		if (a_range >= kDeferredRanges || !AttachedGraphConditions().cpuPipeline)
			return nullptr;
		const auto& entry = Extensions::DeferredRanges()[a_range];
		if (!entry.taken)
			return nullptr;
		a_variant = VariantNow(entry);
		return Direct::TakeWaterRun(a_range, a_variant, AlternateNow(entry));
	}

	std::uint64_t TakeDeferredRunsWithoutChoice()
	{
		return deferredRunsWithoutChoice.exchange(0, std::memory_order_relaxed);
	}
}
