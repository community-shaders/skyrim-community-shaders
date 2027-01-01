#pragma once

#include <rhi.h>

#include <cstdint>
#include <string>
#include <vector>

/**
 * @brief How evenly native's render thread presents, measured on the thread that presents. The render thread's own times say little about
 * it: a present can still wait for a swap chain image behind them.
 *
 * Every ten seconds a summary goes into the log's "queued presents" line. CS_PRESENT_TRACE=1 also writes present-trace.csv at the end, a
 * row a present.
 */
namespace RenderGraph::Engine::Native::PresentTrace
{
	/** @brief Who held the frame back before it was begun. */
	enum class Pacer : std::uint8_t
	{
		None,     // no limit, or a frame the render thread did not make
		Limiter,  // CS's limiter (FrameLimiter.h)
		Reflex,   // Reflex's sleep, with or without a frame limit of its own
		EndWait   // another plugin's limiter inside Renderer::End, whose wait EndWaitMover moves
	};
	const char* Name(Pacer a_pacer);

	/** @brief What a frame waited for before its present was queued, in milliseconds. */
	struct Frame
	{
		std::int64_t startNs = 0;  // after the last wait: the frame's input is read from here on
		Pacer pacer = Pacer::None;
		float gpuWaitMs = 0.0f;
		float limiterSleepMs = 0.0f;
		float reflexSleepMs = 0.0f;
		float movedSleepMs = 0.0f;  // EndWaitMover's
		float endWaitMs = 0.0f;     // from Renderer::End's entry to the Present hook
	};

	bool On();

	/** @brief The frame this thread makes. */
	Frame& Current();
	/** @brief The same, and starts the next. */
	Frame Take();

	/** @brief Presenting thread, after a present that showed something. a_copy is its copy's value on a_timeline. */
	void OnPresent(const Frame& a_frame, std::int64_t a_presentedNs, double a_acquireMs, double a_callMs, const rhi::Timeline& a_timeline, std::uint64_t a_copy);

	/** @brief Presenting thread: the presents since the last call, for the log. */
	std::string TakeSummary();

	/** @brief A named moment in the trace. Any thread. */
	void Mark(const std::string& a_name);
}
