// A snapshot nobody adopted hands its events on to the next one: none is lost, and folding step by step gives what folding at once gives.
#include "Check.h"
#include "Snapshot/Events.h"

using Snapshot::Events;

namespace
{
	Events Make(bool a_breaks, std::uint32_t a_updates, float a_delta)
	{
		return { .breaksHistory = a_breaks, .gameUpdates = a_updates, .gameDelta = a_delta };
	}

	bool Same(const Events& a, const Events& b)
	{
		return a.breaksHistory == b.breaksHistory && a.gameUpdates == b.gameUpdates && a.gameDelta == b.gameDelta;
	}

	void BreaksJoinAndCountsAdd()
	{
		for (const bool older : { false, true })
			for (const bool newer : { false, true }) {
				auto events = Make(newer, 1, 0.25f);
				events.MergeOlder(Make(older, 2, 0.5f));
				Check(events.breaksHistory == (older || newer), "a break on either side is there, and none that neither had");
				Check(events.gameUpdates == 3, "the game updates add");
				Check(events.gameDelta == 0.75f, "the game time adds");
			}
	}

	void ThreeInARow()
	{
		const auto first = Make(true, 1, 0.5f);
		const auto second = Make(false, 0, 0.0f);
		const auto third = Make(false, 1, 0.25f);

		// Each replaced before adoption: the first folds into the second, and that into the third.
		auto folded = second;
		folded.MergeOlder(first);
		auto stepwise = third;
		stepwise.MergeOlder(folded);

		auto direct = third;
		direct.MergeOlder(second);
		direct.MergeOlder(first);
		Check(Same(stepwise, direct), "two steps give what one gives");
		Check(stepwise.gameUpdates == 2 && stepwise.gameDelta == 0.75f, "nothing is counted twice");
		Check(stepwise.breaksHistory, "the oldest snapshot's break is still there");
	}
}

int main()
{
	BreaksJoinAndCountsAdd();
	ThreeInARow();
	return failures ? 1 : 0;
}
