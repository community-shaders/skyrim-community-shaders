// Each bucket of a deferred range is a plain indexed indirect draw with its own stencil reference.

#include "SceneRenderer/Render/Passes/DeferredRanges.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Direct/SiteFrame.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/FrameSlots.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Render/Revision/Epochs.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <OpenRenderGraph/Host/HostAccess.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>

namespace SceneRenderer::Draws
{
	namespace
	{
		/** @brief Render thread, inside the range's trigger. */
		std::uint32_t VariantNow(const Api::DeferredRangeContribution& a_range)
		{
			return a_range.variant ? std::min(a_range.variant(), a_range.variants - 1) : 0u;
		}

		/** @brief Render thread, inside the range's trigger. */
		bool AlternateNow(const Api::DeferredRangeContribution& a_range)
		{
			return a_range.alternate && a_range.alternate();
		}
	}

	struct GpuRange
	{
		std::shared_ptr<const PassFrame> frame;
		// The versions the colour recording resolved.
		std::shared_ptr<const org::BufferVersion> sequences, plainCounts, indices;
		std::array<std::uint32_t, kFramePushWords> framePushWords{};
		std::shared_ptr<const void> frameTextures;  // keeps the words' texture table
		std::uint32_t range = 0;
		bool alternate = false;  // draws the buckets' alternate pipelines
		const char* name = nullptr;
	};

	namespace
	{
		/** @brief Since the last report. The recording thread counts recorded, the render thread the rest. */
		struct GpuRangeStats
		{
			std::uint64_t reached = 0, taken = 0, noBuffers = 0, unready = 0;
			std::array<std::uint64_t, static_cast<std::size_t>(ColourCommit::Missing::NoOwners) + 1> missing{};  // by ColourCommit::Missing
			std::atomic<std::uint64_t> recorded{ 0 };
		};
		std::array<GpuRangeStats, kDeferredRanges> gpuRangeStats;

		/** @brief The version of a_buffer the colour recording drew from: the one a_versions names, else the current one. */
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

	std::shared_ptr<const GpuRange> TakeGpuRange(std::uint32_t a_range, std::uint32_t& a_variant, std::shared_ptr<const void>& a_owners)
	{
		a_variant = 0;
		a_owners.reset();
		if (a_range >= kDeferredRanges || CpuFrame())
			return nullptr;
		const auto& entry = Extensions::DeferredRanges()[a_range];
		auto& stats = gpuRangeStats[a_range];
		++stats.reached;
		auto commit = IndirectDraws::Get().TakeColourCommit(a_range);
		if (commit.missing != ColourCommit::Missing::None) {
			++stats.missing[static_cast<std::size_t>(commit.missing)];
			return nullptr;
		}
		const auto& resources = *commit.resources;
		auto range = std::make_shared<GpuRange>();
		range->sequences = RecordedVersion(*commit.versions, resources.sequences);
		range->plainCounts = RecordedVersion(*commit.versions, resources.plainCounts);
		range->indices = resources.pool ? RecordedVersion(*commit.versions, resources.pool->indices) : nullptr;
		if (!range->sequences || !range->plainCounts || !range->indices) {
			++stats.noBuffers;
			return nullptr;
		}
		range->framePushWords = MainFramePushWords(resources.frameConstantsAddress, resources.frameConstantsRef, resources.frameBlocks.get());
		// The stage's pass runs under a run of its own, which no commit of DCLF's writes.
		HeldFrameWords(range->framePushWords, resources.frameBlocks.get(), range->frameTextures);
		range->range = a_range;
		range->alternate = AlternateNow(entry);
		range->name = entry.timing.data();
		range->frame = std::move(commit.shape);
		a_variant = VariantNow(entry);
		a_owners = std::move(commit.owners);
		++stats.taken;
		return range;
	}

	void RecordGpuRange(const GpuRange& a_range, rhi::CommandList& a_list, std::span<const Direct::Attachment> a_colours, const Direct::Attachment& a_depth)
	{
		if (!a_range.frame || a_colours.empty())
			return;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		const auto& frame = *a_range.frame;
		const auto sequences = a_range.sequences->buffer->GetAPIResource().GetHandle();
		const auto sequencesRef = ::RenderGraph::MakeBufferRef(org::host::Device(*host), sequences, 0, std::source_location::current());
		const auto counts = a_range.plainCounts->buffer->GetAPIResource().GetHandle();
		const Direct::detail::SiteRendering pass(a_range.name, a_colours, a_depth, { .width = frame.width, .height = frame.height, .minDepth = frame.minDepth, .maxDepth = frame.maxDepth });
		Direct::detail::RecordRangePass(a_list, pass, [&] {
			a_list.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
			a_list.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
			// As the colour pass's plain buckets have.
			a_list.BindLayout(frame.indirect.zLayout);
			a_list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kFramePushWords, a_range.framePushWords.data());
			a_list.SetIndexBuffer(rhi::IndexBufferView{ a_range.indices->buffer->GetAPIResource().GetHandle(), 0, 0, rhi::Format::R16_UInt });
			// The buckets come ordered by stencil reference.
			std::uint32_t reference = ~0u;
			for (const auto& call : frame.plainPlan->deferred[a_range.range]) {
				if (call.stencilRef != reference) {
					reference = call.stencilRef;
					a_list.SetStencilRef(reference);
				}
				RecordBucketDraw(a_list, PlainDepthDraws(frame.indirect), sequences, sequencesRef, call.first, a_range.alternate ? call.alternate : call.pipeline, counts, call.countWord, call.capacity);
			}
		});
		gpuRangeStats[a_range.range].recorded.fetch_add(1, std::memory_order_relaxed);
	}

	bool GpuRangeHostsReady()
	{
		for (std::uint32_t r = 0; r < kDeferredRanges; ++r) {
			const auto& entry = Extensions::DeferredRanges()[r];
			if (!entry.hostReady || entry.hostReady())
				continue;
			++gpuRangeStats[r].unready;
			static std::array<std::atomic<bool>, kDeferredRanges> logged{};
			if (!logged[r].exchange(true, std::memory_order_relaxed))
				logger::info("[DCLF] deferred range {}: the stage pass that draws it is not in the frame's graphs yet, so the frame claims no draws", entry.name);
			return false;
		}
		return true;
	}

	std::string TakeGpuRangeReport()
	{
		std::string text;
		for (std::uint32_t r = 0; r < kDeferredRanges; ++r) {
			const auto& entry = Extensions::DeferredRanges()[r];
			auto& f = gpuRangeStats[r];
			const auto recorded = f.recorded.exchange(0, std::memory_order_relaxed);
			using Missing = ColourCommit::Missing;
			const auto missing = [&](Missing a_what) { return f.missing[static_cast<std::size_t>(a_what)]; };
			const bool failed = missing(Missing::NoShape) || missing(Missing::NoOwners) || f.noBuffers;
			text += fmt::format(
				"[DCLF] deferred range {} (drawn by its stage): reached {} batches, {} handed to the stage, {} recorded; not handed: {} without this frame's colour "
				"commit, {} with no bucket, {} without the colour shape, {} without owners, {} without the buffers{}; {} frames claimed nothing for want of its "
				"stage pass\n",
				entry.name, f.reached, f.taken, recorded, missing(Missing::NoCommit), missing(Missing::Empty), missing(Missing::NoShape), missing(Missing::NoOwners), f.noBuffers, failed ? " <- NO COLOUR PAYLOAD" : "", f.unready);
			f.reached = f.taken = f.noBuffers = f.unready = 0;
			f.missing = {};
		}
		return text;
	}

	Direct::detail::SiteRun* TakeCpuRange(std::uint32_t a_range, std::uint32_t& a_variant)
	{
		a_variant = 0;
		if (a_range >= kDeferredRanges || !CpuFrame())
			return nullptr;
		const auto& entry = Extensions::DeferredRanges()[a_range];
		a_variant = VariantNow(entry);
		return Direct::TakeWaterRun(a_range, AlternateNow(entry));
	}
}
