// The light attach gate: an unchanged light is walked again within the refresh interval, however far the frame count moves between two visits.
#include "Check.h"
#include "Features/LightLimitFix/LightAttachGate.h"

namespace
{
	constexpr std::uint32_t kRefresh = 60;

	void RefreshesAtEveryStep(std::uint64_t a_step)
	{
		LightAttachGate::Tracker tracker;
		const LightAttachGate::Signature signature{};
		int lights[8]{};
		std::uint64_t lastWalk[8]{};
		for (std::uint64_t frame = 1; frame < 2000; frame += a_step) {
			for (int i = 0; i < 8; ++i) {
				if (tracker.ShouldWalk(&lights[i], signature, frame, kRefresh)) {
					tracker.RecordWalk(&lights[i], signature);
					lastWalk[i] = frame;
				}
				Require(frame - lastWalk[i] < kRefresh + a_step, "a light missed its refresh");
			}
		}
	}

	void WalksOnlyWhenDue()
	{
		LightAttachGate::Tracker tracker;
		LightAttachGate::Signature signature{};
		int light = 0;
		int walks = 0;
		for (std::uint64_t frame = 1; frame <= 600; ++frame) {
			if (tracker.ShouldWalk(&light, signature, frame, kRefresh)) {
				tracker.RecordWalk(&light, signature);
				++walks;
			}
		}
		Require(walks <= 12, "an unchanged light was walked more often than its refresh");
		signature[0] = 1;
		Require(tracker.ShouldWalk(&light, signature, 601, kRefresh), "a changed light was not walked");
		Require(tracker.ShouldWalk(&light, signature, 602, 0), "a refresh of 0 skipped a light");
	}
}

int main()
{
	for (const std::uint64_t step : { 1, 2, 3, 7, 60, 61 })
		RefreshesAtEveryStep(step);
	WalksOnlyWhenDue();
}
