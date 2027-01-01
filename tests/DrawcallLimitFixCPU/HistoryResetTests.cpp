// When a pass that blends with its own last output starts that history again (HistoryReset).
#include "Check.h"
#include "RenderGraph/Frame/HistoryReset.h"

namespace
{
	using RenderGraph::Frame::HistoryReset;

	constexpr HistoryReset::Key kDlss{ 0, 1, 3840, 2160 }, kFsr{ 1, 1, 3840, 2160 }, kDlssSmall{ 0, 1, 1920, 1080 };

	/** @brief A run that is made. Returns whether it reset. */
	bool Run(HistoryReset& a_history, const HistoryReset::Key& a_key, std::uint32_t a_breaks)
	{
		const auto order = a_history.Next(a_key, a_breaks);
		if (order)
			order->Served();
		return order != nullptr;
	}
}

int main()
{
	{
		HistoryReset history;
		Require(Run(history, kDlss, 0), "the first run resets");
		Require(!Run(history, kDlss, 0), "the next one blends");
		Require(Run(history, kDlss, 1), "a break resets");
		Require(!Run(history, kDlss, 1), "a break resets once");
		// Break 2 comes in a frame without a run.
		Require(Run(history, kDlss, 2), "a break without a run is still wanted by the next run");
		Require(Run(history, kFsr, 2), "another method resets");
		Require(Run(history, kDlss, 2), "going back to the first method resets");
		Require(Run(history, kDlssSmall, 2), "another size resets");
		history.Stale();
		Require(Run(history, kDlssSmall, 2), "a world drawn without the pass resets");
		Require(!Run(history, kDlssSmall, 2), "and once only");
	}
	{
		HistoryReset history;
		(void)Run(history, kDlss, 0);
		(void)history.Next(kDlss, 1);  // the run was refused before it recorded
		Require(Run(history, kDlss, 1), "a refused run leaves the reset wanted");
		Require(!Run(history, kDlss, 1), "until a run made it");

		// Recorded late: the next frame is asked for before the one with the reset has run.
		auto late = history.Next(kDlss, 2);
		Require(late != nullptr, "the break's run resets");
		Require(history.Next(kDlss, 2) == nullptr, "the run after it does not reset as well");
		late.reset();  // its run was dropped
		Require(Run(history, kDlss, 2), "a dropped run leaves the reset wanted");
	}
	{
		// The game asks for the pass while the build it runs on has none: nothing is queued in those frames.
		HistoryReset history;
		(void)Run(history, kDlss, 0);
		history.Stale();
		for (int frame = 0; frame < 3; ++frame) {
			Require(history.Next(kDlss, 0) != nullptr, "each frame that queued nothing leaves the reset wanted");
			history.Stale();
		}
		Require(Run(history, kDlss, 0), "the first queued run resets");
		Require(!Run(history, kDlss, 0), "and only that one");
	}
	{
		// A command list may outlive the history.
		std::shared_ptr<HistoryReset::Order> order;
		{
			HistoryReset history;
			order = history.Next(kDlss, 0);
		}
		order.reset();
	}
}
