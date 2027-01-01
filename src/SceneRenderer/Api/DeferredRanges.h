#pragma once

// Deferred ranges: objects the colour segment culls once and a CS stage's pass draws later. Water uses them for its mask and surface.
// The owner takes a range at its batch with Draws::TakeGpuRange (TakeCpuRange in a CPU-driven frame) and its pass records it with
// Draws::RecordGpuRange, so the schedule has no epoch for it. A bucket holds one stencil reference, which cannot change within an
// indirect draw. A frame input that changes the technique, such as the camera under water, picks between two pipelines of a key. Both
// are built before the key is usable, so a switch waits for nothing.

#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/Api/DrawFamilies.h"
#include "SceneRenderer/Api/ProgramKey.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace SceneRenderer::Api
{
	/** @brief Core's fixed slot per deferred range, with its count words and sequence range. */
	enum class DeferredRangeSlot : std::uint8_t
	{
		Range0,
		Range1,
		Count,
	};
	inline constexpr std::size_t kDeferredRanges = static_cast<std::size_t>(DeferredRangeSlot::Count);
	inline constexpr std::uint32_t kDeferredRangeTargets = 4;
	inline constexpr std::uint32_t kDeferredRangeVariants = 2;

	/**
	 * @brief A range pipeline's state, as indices into the engine's state tables. Ranges draw after the deferred pass, so they blend with
	 * the engine's own table entry and not Community Shaders' deferred variant.
	 */
	struct DeferredRangeState
	{
		std::uint8_t blendMode = 0, alphaToCoverage = 0, writeMode = 0, blendExtra = 0;  // the blend table, [7][2][13][2]
		std::uint8_t depthMode = 0, stencilMode = 0;                                     // the depth-stencil table
		// The stencil write mask the engine's state must have, which catches a wrong mode index: such a key is not drawn. 0 skips the check.
		std::uint8_t stencilWriteMask = 0;
		bool twoSided = true;
		bool operator==(const DeferredRangeState&) const = default;
	};

	/**
	 * @brief A deferred range. "Pipeline lane" callbacks are pure. variant and alternate run on the render thread at the epoch's submission.
	 *
	 * - family: built as ProgramBuild::DeferredRanges.
	 * - name: used in the report. timing: the nvperf range of its draws. Both are string literals.
	 * - draws: snapshot builder, once per key slot per plan, pure. Whether a key draws in this range, and its stencil reference there.
	 * - target: render thread. Colour target a_index of set a_variant, or null past the last one. The pass loads and stores them with the main
	 *   depth and stencil. Every set must have set 0's formats, which the pipelines are built for.
	 * - variants: the number of target sets. Past 1, each is a pass of its own recorded at execution. variant picks this frame's.
	 * - programKey: pipeline lane. The key whose program draws this range. Null draws the key's own program.
	 * - alternateKey: pipeline lane. The key whose program draws in the frames alternate picks. An unchanged key has one pipeline.
	 * - state: pipeline lane. Returns false for a key that is not drawn.
	 * - hostReady: render thread, at the frame's coverage. Whether the pass that draws the range is in this frame's graphs. False keeps the
	 *   frame from claiming the draws. Null is always ready.
	 */
	struct DeferredRangeContribution
	{
		DeferredRangeSlot slot = DeferredRangeSlot::Count;
		std::string_view name, timing;
		ProgramFamily family = ProgramFamily::Count;
		bool (*draws)(const ProgramKey& a_key, std::uint8_t& a_stencilRef) = nullptr;
		FrameAnchors::Texture (*target)(std::uint32_t a_variant, std::uint32_t a_index) = nullptr;
		std::uint32_t variants = 1;
		std::uint32_t (*variant)() = nullptr;
		ProgramKey (*programKey)(const ProgramKey& a_key) = nullptr;
		ProgramKey (*alternateKey)(const ProgramKey& a_key) = nullptr;
		bool (*alternate)() = nullptr;
		bool (*state)(const ProgramKey& a_key, DeferredRangeState& a_state) = nullptr;
		bool (*hostReady)() = nullptr;
	};
}
