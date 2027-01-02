#pragma once

// The last presents and the last slow ones, always kept, for a capture's history/presents.csv and history/slow-presents.txt: what each waited
// for, what frame generation had and did, and how far the camera turned. While a present is slow, the hang watchdog's thread reads the
// stack of the thread that presents, which names who it waits for.

#include "RenderGraph/Frame/PresentationConfig.h"

#include <chrono>
#include <cstdint>
#include <string>

namespace RenderGraph::Engine::Native::PresentTrace
{
	struct Frame;
}

namespace Diagnostics::History::Presents
{
	/** @brief What frame generation has of a frame, as its present is queued. */
	struct FrameGenInputs
	{
		FrameGen::Method method = FrameGen::Method::kNone;
		// The frame's id with Reflex and DLSS-G, and the ids the newest camera constants and inputs were given under.
		std::uint32_t marker = 0, constants = 0, inputs = 0;
		const char* skipped = nullptr;  // why the frame has no inputs, a literal. Null when it has
	};

	/** @brief What the render thread knows of a frame. It travels with the queued present. */
	struct Queued
	{
		std::int64_t at = 0;  // steady_clock, nanoseconds
		std::uint64_t frame = 0;
		float cameraTurn = 0.0f;  // degrees since the last present's frame
		float cameraMove = 0.0f;  // game units
		FrameGenInputs frameGen;
	};

	/** @brief The render owner, as it queues a present. */
	Queued Queue(const FrameGenInputs& a_frameGen);

	/** @brief One queued present on the thread that presents, from before its waits to its end. */
	class Presenting
	{
	public:
		Presenting();
		~Presenting();
		Presenting(const Presenting&) = delete;
		Presenting& operator=(const Presenting&) = delete;

		/** @brief Inside one, after a present that showed something. a_waited: when its waits for other work were over. */
		static void Shown(const Queued& a_queued, const RenderGraph::Engine::Native::PresentTrace::Frame& a_frame, std::chrono::steady_clock::time_point a_waited,
			double a_acquireMs, double a_callMs);
	};

	/** @brief The thread that presents, after a present: what DLSS-G says of it. */
	void NoteGenerated(std::uint32_t a_framesShown, std::uint32_t a_status);

	/** @name The hang watchdog's thread */
	/** @{ */
	/** @brief Signalled when a present gets slow. */
	void* SlowEvent();
	/** @brief Reads the stack of a present that is slow now. False when none is, or enough of it was read. */
	bool SampleSlow();
	/** @} */

	/** @name A capture's files. Any thread. a_startNs: the window's start */
	/** @{ */
	std::string Csv(std::int64_t a_startNs);
	std::string Slow(std::int64_t a_startNs);
	/** @} */
}
