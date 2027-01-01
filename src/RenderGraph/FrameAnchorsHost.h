#pragma once

// What the frame's driver asks of the frame anchors. Not for features: tools/layer-rules.txt refuses the include.

#include "RenderGraph/FrameAnchors.h"

#include <cstdint>
#include <string_view>
#include <vector>

namespace FrameAnchors
{
	/** @brief Makes the calling thread the render owner, at each Renderer::Begin (SE 75460, AE 77245). */
	void ClaimRenderOwnership();

	/** @brief SKSE loads plugins on the engine's main thread. */
	void LatchMainThread();

	/** @brief Ends the stage's world steps for this frame. Later taps of their anchors go to its other steps or to none. Render owner. */
	void EndWorldSteps(RenderGraph::Frame::SegmentId a_segment);

	/** @brief Ends the stages before a_segment that are still open, in order. Render owner. */
	void EndStagesBefore(RenderGraph::Frame::SegmentId a_segment);

	/** @brief At Renderer::Begin, each segment takes its slot's schedule. One with no schedule on the attached build is absent, with graph 0. */
	void BeginFrame(RenderGraph::Frame::Description& a_frame);

	/** @brief The CS stages' epochs. */
	std::vector<std::uint32_t> SegmentEpochs();

	/** @brief GPU work is about to be submitted. The stages before a_segment's, an epoch's Segment value, end first. Render owner. */
	void BeforeGpuWork(const char* a_why, std::uint32_t a_segment = UINT32_MAX);

	struct SegmentNames
	{
		const char* label;
		const char* inputs;
		const char* profiler;
	};
	const SegmentNames* NamesOf(std::uint32_t a_segment);

	/** @brief Builds the graphs waiting clients need before the first frame, and returns whether all joined. False after the first present,
	*  when the build manager does it. */
	bool BuildPending(std::string_view a_caller);

	/** @brief Before the first frame, asks for the UI stage's recording for every slot. */
	void PrimeStages(std::string_view a_caller);

	/** @brief Every epoch of the recipe table, in frame order. */
	std::vector<std::uint32_t> EpochOrder();

	/** @brief Adds the anchors' extension, before any graph is built. */
	void Attach(org::GraphHost& a_host);
}
