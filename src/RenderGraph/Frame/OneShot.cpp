#include "RenderGraph/Frame/OneShot.h"

#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"

#include <algorithm>
#include <atomic>
#include <utility>
#include <vector>

namespace RenderGraph::Frame
{
	struct OneShot::State
	{
		std::string name;
		std::function<std::uint64_t()> output;
		std::uint64_t requested = 0;
		std::atomic<std::uint64_t> completed{ 0 };
		std::uint64_t completedVersion = 0;  // the output version the completed work wrote
		std::uint64_t dueSince = 0;          // the first frame Expect found it due, 0 while it is not
		std::uint64_t expectedFrame = 0;
		std::uint64_t handledFrame = 0;  // the last frame it was taken or offered in

		std::uint64_t Version() const { return output ? output() : 0; }

		bool Due() const
		{
			const auto done = completed.load(std::memory_order_relaxed);
			if (requested > done)
				return true;
			if (!done)
				return false;
			const auto version = Version();
			return version && version != completedVersion;
		}
	};

	namespace
	{
		/** @brief The requests a pass was expected to take this frame. Render owner. */
		std::vector<std::shared_ptr<void>>& Expected()
		{
			static std::vector<std::shared_ptr<void>> expected;
			return expected;
		}
	}

	OneShot::OneShot(std::string a_name, std::function<std::uint64_t()> a_output) :
		state(std::make_shared<State>())
	{
		state->name = std::move(a_name);
		state->output = std::move(a_output);
	}

	std::uint64_t OneShot::Request()
	{
		return ++state->requested;
	}

	void OneShot::RequestUpTo(std::uint64_t a_number)
	{
		state->requested = (std::max)(state->requested, a_number);
	}

	bool OneShot::Due() const
	{
		return state->Due();
	}

	void OneShot::Take()
	{
		state->handledFrame = FrameClock::BeginFrame();
		FrameAnchors::AfterSubmit([taken = state, number = state->requested, version = state->Version()] {
			taken->completedVersion = version;
			taken->dueSince = 0;
			taken->completed.store((std::max)(taken->completed.load(std::memory_order_relaxed), number), std::memory_order_release);
		});
	}

	void OneShot::Offer()
	{
		state->handledFrame = FrameClock::BeginFrame();
	}

	void OneShot::Expect()
	{
		if (!state->Due()) {
			state->dueSince = 0;
			return;
		}
		const auto frame = FrameClock::BeginFrame();
		if (!state->dueSince)
			state->dueSince = frame;
		if (std::exchange(state->expectedFrame, frame) != frame)
			Expected().push_back(state);
	}

	std::uint64_t OneShot::Completed() const
	{
		return state->completed.load(std::memory_order_acquire);
	}

	void OneShot::CheckExpected()
	{
		for (const auto& entry : std::exchange(Expected(), {})) {
			const auto& shot = *static_cast<const State*>(entry.get());
			// The first frame that finds a request due may have planned its passes before the request came.
			if (shot.handledFrame == shot.expectedFrame || !shot.dueSince || shot.dueSince == shot.expectedFrame || !shot.Due())
				continue;
			Driver::NoteTapError(Driver::TapError::Untaken, SegmentId::Count,
				fmt::format("{}, due since frame {}, was not taken at frame {}", shot.name, shot.dueSince, shot.expectedFrame));
		}
	}
}
