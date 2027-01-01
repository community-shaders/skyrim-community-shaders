#pragma once

#include <ORGModuleServices/Async/InboxQueue.h>
#include <ORGModuleServices/Async/SerializedTaskPump.h>

#include <utility>
#include <vector>

// How a job's scene table gets from the main thread's cut to its readers: the lane makes it, and calls the cut's readers with it.
namespace SceneRenderer::ScenePublish
{
	/** @brief Tests stop a thread at these points. Nothing in the plugin. */
	struct NoStops
	{
		static void At() noexcept {}
	};

	/**
	 * @brief The lane: one table for all the cuts that wait, each with `readers` that are called with it here. a_make(cuts) is called after
	 * the cuts were taken, so the table has every write before each of them. False when none waited.
	 */
	template <class Cut, class Make>
	bool ShareTable(org::async::InboxQueue<Cut>& a_cuts, Make&& a_make)
	{
		std::vector<Cut> cuts;
		for (Cut cut; a_cuts.TryPop(cut);)
			cuts.push_back(std::move(cut));
		if (cuts.empty())
			return false;
		const auto table = a_make(std::as_const(cuts));
		// Oldest first: their readers dispatch jobs in that order.
		for (const auto& cut : cuts)
			for (const auto& reader : cut.readers)
				reader(table);
		return true;
	}

	/**
	 * @brief Runs a_lane here, or asks the thread that runs it for one more pass. Never waits. The lane's own wake may wait behind other jobs.
	 */
	template <class Points = NoStops>
	void RunLaneNow(org::async::SerializedTaskPump& a_lane)
	{
		if (a_lane.TryRunInline())
			return;
		Points::At();
		// The running pass may have looked for work before ours was sent. If it ended meanwhile, the request left a wake that nobody may
		// come for: run it here.
		if (a_lane.Notify()) {
			Points::At();
			(void)a_lane.TryRunInline();
		}
	}
}
