#pragma once

// Deferred ranges: objects the colour segment culls once and a later epoch draws, bucket by bucket, each bucket with its own
// stencil reference. Water is the first user: its mask and its surface. The slots are Core's, and a registration names them.
//
// - Which objects: every object whose pipeline key belongs to a program family built as ProgramBuild::DeferredRanges. Such an object
//   gets view bit kViewWater alone, so it is never a depth segment input and never writes the HZB.
// - The cull: the colour segment's BuildDraws, frustum then the HZB the depth epoch built, once per object.
// - The draws: plain indexed indirect draws from the index pool, one per bucket of (set index, stencil reference), in the Z-prepass
//   layout and the plain draw signature. Not device-generated commands, since the stencil reference cannot change per sequence.
// - The epoch: an epoch of the schedule that shares main.colour's shape and lists the range's pass key ("core.deferred-range0" or
//   "core.deferred-range1"). Its owner submits it at its trigger with Draws::SubmitDeferredEpoch. While nobody registers the range,
//   the pass is absent and such an epoch is dormant.
// - Or a CS stage's pass draws it (RenderGraph::Frame::Recipes::WaterInDeferredStage): the owner takes the range at its batch with
//   Draws::TakeGpuRange and records it with Draws::RecordGpuRange, and the schedule has no epoch for it.
// - Targets that change by frame: a range may have several target sets. Core makes one pass per set, recorded at execution and
//   keyed by its skip answer, and each frame draws only the set the range's variant picks at the submission.
// - Programs that change by frame: a key's descriptors never depend on the frame, so a frame input that changes the technique (the
//   camera under water) picks between two pipelines of the key instead: its own and its alternate. Both are built before the key is
//   usable, so a frame that switches waits for nothing.

#include "SceneRenderer/Api/DrawFamilies.h"
#include "RenderGraph/FrameAnchors.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace SceneRenderer::Api
{
	/** @brief Core's fixed slot per deferred range. Its pass key, count words and sequence range are Core's. */
	enum class DeferredRangeSlot : std::uint8_t
	{
		Range0,  // pass key "core.deferred-range0"
		Range1,  // pass key "core.deferred-range1"
		Count,
	};
	inline constexpr std::size_t kDeferredRanges = static_cast<std::size_t>(DeferredRangeSlot::Count);
	/** @brief The most colour targets a deferred range's pass binds. */
	inline constexpr std::uint32_t kDeferredRangeTargets = 4;
	/** @brief The most target sets a deferred range chooses between by frame. */
	inline constexpr std::uint32_t kDeferredRangeVariants = 2;

	/** @brief A pipeline key as a deferred range sees it. The same fields as Core's PipelineKey. */
	struct DeferredKey
	{
		std::uint32_t vertexDescriptor = 0;
		std::uint32_t pixelDescriptor = 0;
		std::uint32_t rasterFlags = 0;
		std::uint32_t passDescriptor = 0;
		std::uint64_t vertexLayout = 0;
	};

	/**
	 * @brief A range pipeline's fixed-function state, as indices into the engine's state tables. Core reads the engine's state objects
	 * on the render thread. A range draws after the deferred pass, so its blend state is the engine's own table entry, not Community
	 * Shaders' deferred variant.
	 */
	struct DeferredRangeState
	{
		std::uint8_t blendMode = 0, alphaToCoverage = 0, writeMode = 0, blendExtra = 0;  // the blend table, [7][2][13][2]
		std::uint8_t depthMode = 0, stencilMode = 0;                                     // the depth-stencil table
		// The stencil write mask the engine's state at these indices must have. Another mask keeps the key native, so a wrong mode
		// index is caught at the state read. 0 skips the check.
		std::uint8_t stencilWriteMask = 0;
		bool twoSided = true;
		bool operator==(const DeferredRangeState&) const = default;
	};

	/**
	 * @brief A deferred range.
	 *
	 * - family: the program family whose keys the range draws. Its build must be ProgramBuild::DeferredRanges.
	 * - name: the nvperf range "cs.dclf.deferred.<name>" and the report name.
	 * - draws: snapshot builder, once per key slot per plan. Whether a key draws in this range, and its stencil reference there.
	 *   A pure function of the key. Core groups the range's draws into buckets by set index, ordered by stencil reference.
	 * - target: render thread, at the graph's build and when the pipelines read the targets' formats. Target set a_variant's colour
	 *   target a_index, or a null texture past the last one. The pass loads and stores them. Depth and stencil are the main depth, loaded
	 *   and stored. Every set must have set 0's formats, since the pipelines are built for set 0.
	 * - variants: the target sets, 1 to kDeferredRangeVariants. Past 1, each set is a pass of its own recorded at execution.
	 * - variant: render thread, inside the epoch's trigger, at its submission. This frame's target set. Null always picks set 0.
	 * - programKey: the pipeline lane, pure. The key whose program draws this range, such as another technique of the same shape.
	 *   Null draws the key's own program.
	 * - alternateKey: the pipeline lane, pure. The key whose program draws this range in the frames alternate picks, with the same state.
	 *   A key it returns unchanged has one pipeline for every frame. Null for a range whose program never depends on the frame.
	 * - alternate: render thread, inside the epoch's trigger, at its submission. Whether this frame draws the alternate programs. Set
	 *   exactly when alternateKey is.
	 * - state: the pipeline lane, pure. The range pipeline's state for a key. False keeps the key native.
	 * - hostReady: render thread, at the frame's coverage, while a CS stage's pass draws the range. Whether that pass is in this frame's
	 *   graphs. False keeps the frame from claiming draws, since nothing would draw the range's members. Null is always ready.
	 */
	struct DeferredRangeContribution
	{
		DeferredRangeSlot slot = DeferredRangeSlot::Count;
		std::string_view name;
		ProgramFamily family = ProgramFamily::Count;
		bool (*draws)(const DeferredKey& a_key, std::uint8_t& a_stencilRef) = nullptr;
		FrameAnchors::Texture (*target)(std::uint32_t a_variant, std::uint32_t a_index) = nullptr;
		std::uint32_t variants = 1;
		std::uint32_t (*variant)() = nullptr;
		DeferredKey (*programKey)(const DeferredKey& a_key) = nullptr;
		DeferredKey (*alternateKey)(const DeferredKey& a_key) = nullptr;
		bool (*alternate)() = nullptr;
		bool (*state)(const DeferredKey& a_key, DeferredRangeState& a_state) = nullptr;
		bool (*hostReady)() = nullptr;
	};
}
