#pragma once

// The deferred ranges' draws, handed to the CS stage passes that draw them (Api/DeferredRanges.h).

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
	namespace detail
	{
		struct SiteRun;
	}
	struct Attachment;
}

namespace SceneRenderer::Draws
{
	/** @brief A deferred range of this frame's colour commit, for a CS stage's pass to draw. */
	struct GpuRange;

	/**
	 * @brief Render thread, at a deferred range's engine batch in a CPU-driven frame. The colour commit's CPU-culled draws of a_range, into
	 * the target set a_variant picks now with the programs the range picks now. Null without a CPU-driven graph, a registered range or a
	 * commit that opened one.
	 */
	Direct::detail::SiteRun* TakeCpuRange(std::uint32_t a_range, std::uint32_t& a_variant);

	/**
	 * @brief Render thread, TakeCpuRange's counterpart in a GPU-driven frame. Null also when the range has no bucket. a_owners gets what the
	 * drawing pass's run holds until its execution retires; the range itself must be held as long.
	 */
	std::shared_ptr<const GpuRange> TakeGpuRange(std::uint32_t a_range, std::uint32_t& a_variant, std::shared_ptr<const void>& a_owners);

	/**
	 * @brief The thread recording the CS pass. Draws a_range's buckets into the variant's targets and the main depth. A full barrier comes
	 * first, because the colour epoch wrote the buckets and the pass declares none of DCLF's buffers. Leaves the stencil reference at 0.
	 */
	void RecordGpuRange(const GpuRange& a_range, rhi::CommandList& a_list, std::span<const Direct::Attachment> a_colours, const Direct::Attachment& a_depth);

	/** @brief Render thread, at the frame's coverage. Whether every registered range is hostReady. */
	bool GpuRangeHostsReady();

	/** @brief Render thread. The report lines since the last call. */
	std::string TakeGpuRangeReport();
}
