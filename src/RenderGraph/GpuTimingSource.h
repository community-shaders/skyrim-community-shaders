#pragma once

#include "RenderGraph/RenderGraphRuntime.h"

#include <ORGModuleServices/Host/PresentTimings.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief The render graph's GPU times, from its own timestamp queries: one collector, which gives each present's epochs to the profiler,
 * a diagnostic capture and the event timers' log once all of them completed.
 *
 * Kept recordings carry timestamps only while one of them wants pass times (RenderGraphRuntime::NoteFrameBegin) or with
 * CS_ORG_RECORDING_TIMESTAMPS. Everything runs on the render owner's thread unless a function says otherwise.
 */
namespace GpuTimingSource
{
	using org::services::host::Frame;
	using org::services::host::Queue;
	using org::services::host::Range;
	using org::services::host::RangeKind;

	/** @brief After the runtime submitted the epoch. */
	void OnEpochSubmitted(std::uint64_t a_hostFrame, RenderGraphRuntime::Segment a_segment);

	/** @brief The host's completed-frame callback, on the host thread with async epochs. */
	void OnCompletedFrame(std::uint64_t a_hostFrame, const org::runtime::IStatisticsService& a_stats);

	/** @brief Hands on every earlier present whose epochs have all completed, oldest first. */
	void OnPresent();

	/** @brief The next a_epochs completed epochs log each graphics range in GPU order ("[TSDUMP]"). */
	void DumpEpochs(std::uint32_t a_epochs);

	/** @name The event timers' log (CS_GPU_EVENT_TIMERS)
	 * @{ */

	/** @brief Never in Release builds. Any thread. */
	bool Collecting();

	/** @brief A range timed outside the graph's queries, such as the native present copy, for a row of its own. Any thread. */
	void AddExternalRange(Range a_range);

	/** @brief Frames from the next one on form a window, logged as one block once its last frame has completed; "-" is not logged. Windows
	*  replace the interval's log (the org:gpu-window test command). */
	void StartWindow(std::string_view a_label);
	/** @} */

	/** @name A diagnostic capture's
	 * @{ */

	/** @brief One timed range of a captured epoch. */
	struct CapturedPass
	{
		enum class Kind : std::uint8_t
		{
			Pass,        // on the graphics queue
			Sub,         // a range inside its pass (BeginRecordingSubRange)
			Barrier,     // around a pass
			OtherQueue,  // on the compute or copy queue, with that queue's ticks
		};
		std::string name;
		double inclusiveMs = 0.0;
		double exclusiveMs = 0.0;  // Pass only: from the previous pass's end, so overlapping passes are not counted twice
		Kind kind = Kind::Pass;
		double beginMs = 0.0;  // on its queue's clock, the same for every epoch
	};
	struct CapturedEpoch
	{
		std::uint64_t renderFrame = 0;  // State::frameCount at the submission
		RenderGraphRuntime::Segment segment = RenderGraphRuntime::Segment::Count;
		double spanMs = 0.0;  // the graphics queue's first pass begin to last pass end
		std::vector<CapturedPass> passes;
	};

	/** @brief Has every pass timed from now on, which records the kept passes again, and collects epochs until EndCapture. */
	void BeginCapture();
	void EndCapture();
	bool Capturing();

	/** @brief Whether an epoch (of a_segment, or of any with Count) submitted since BeginCapture has completed with pass times. */
	bool CaptureReady(RenderGraphRuntime::Segment a_segment = RenderGraphRuntime::Segment::Count);

	/** @brief The epochs handed on since the last call, in submission order. */
	std::vector<CapturedEpoch> TakeCapturedEpochs();
	/** @} */
}
