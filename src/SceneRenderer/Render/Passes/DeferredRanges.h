#pragma once

// The deferred ranges' draw passes and their shared epoch's submission (Api/DeferredRanges.h).

#include "SceneRenderer/Api/Passes.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace rhi
{
	class CommandList;
}

namespace SceneRenderer::Direct
{
	struct WaterTarget;
}

namespace SceneRenderer::Draws
{
	/** @brief A deferred range of this frame's colour commit, for a CS stage's pass to draw (TakeGpuRange). Defined in DeferredRanges.cpp. */
	struct GpuRange;

	/** @brief Core's pass definitions, one per deferred range slot: "core.deferred-range0" and "core.deferred-range1". */
	std::span<const Api::PassDef> DeferredRangePassDefs();

	/**
	 * @brief Render thread, inside a_epoch's trigger scope. Submits a_epoch, an epoch sharing main.colour's shape whose passes draw
	 * deferred ranges, at most once a frame and only after this frame's colour epoch. Skipped, boundary included, while no deferred
	 * range has a bucket, and always for a dormant epoch. Each range draws the target set and the programs it picks now. Returns whether it
	 * was submitted.
	 */
	bool SubmitDeferredEpoch(std::uint32_t a_epoch, std::uint32_t a_range);

	/**
	 * @brief Render thread, at a deferred range's engine batch in a CPU-driven frame. The colour commit's CPU-culled draws of range
	 * a_range, drawn into the target set a_variant picks now with the programs the range picks now (Direct::RecordWaterDraws), or null:
	 * not a CPU-driven graph, the range is not registered, or the commit opened none.
	 */
	void* TakeCpuRange(std::uint32_t a_range, std::uint32_t& a_variant);

	/** @brief Any thread. The runs since the last call whose passes found no target set chosen, so drew nothing of their range. */
	std::uint64_t TakeDeferredRunsWithoutChoice();

	/**
	 * @brief Render thread, at a deferred range's engine batch in a GPU-driven frame whose CS stage draws the range
	 * (RenderGraph::Frame::Recipes::WaterInDeferredStage). The colour commit's draws of range a_range, into the target set a_variant
	 * picks now with the programs the range picks now, or null: a CPU-driven frame, the range is not registered, no colour commit this
	 * frame, or no bucket of the range.
	 * a_owners gets what the drawing pass's run holds until its execution retires; the range itself must be held as long.
	 */
	std::shared_ptr<const GpuRange> TakeGpuRange(std::uint32_t a_range, std::uint32_t& a_variant, std::shared_ptr<const void>& a_owners);

	/**
	 * @brief The thread recording the CS pass. Records a_range's bucket draws into a_list after a full barrier (the colour epoch wrote
	 * the buckets, and the pass declares none of DCLF's buffers), in a rendering of a_colours (the variant's target set) and the main
	 * depth and stencil. Leaves the list's stencil reference at 0.
	 */
	void RecordGpuRange(const GpuRange& a_range, rhi::CommandList& a_list, std::span<const Direct::WaterTarget> a_colours, const Direct::WaterTarget& a_depth);

	/**
	 * @brief Render thread, at the frame's coverage. While CS stages draw the deferred ranges, whether every registered range's stage
	 * pass is in the frame's graphs (DeferredRangeContribution::hostReady). Always true while the ranges have epochs.
	 */
	bool GpuRangeHostsReady();

	/** @brief Render thread. The report lines of the ranges CS stages draw since the last call, empty while they have epochs. */
	std::string TakeGpuRangeReport();
}
