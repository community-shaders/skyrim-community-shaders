// The readback regions' entries: each leaves once its own run is done, also when that run never commits again.
#include "Check.h"
#include "SceneRenderer/Render/Readback/ArmedRegions.h"

#include <memory>
#include <vector>

namespace
{
	using Held = std::shared_ptr<int>;
	using Regions = SceneRenderer::Draws::ArmedRegions<Held>;

	std::vector<int> Completed(Regions& a_regions, std::uint64_t a_completed)
	{
		std::vector<int> taken;
		a_regions.TakeCompleted(a_completed, [&](std::uint32_t, Held&& a_value) { taken.push_back(*a_value); });
		return taken;
	}

	void LeavesWithoutAnotherCommit()
	{
		Regions regions;
		regions.Resize(4);
		const auto tables = std::make_shared<int>(7);
		regions.Arm(0, tables);
		regions.Arm(1, tables);
		Check(Completed(regions, ~0ull).empty(), "a run that was not submitted yet is not done");
		int asked = 0;
		regions.Submitted([&] { ++asked; return 10ull; });
		Check(asked == 1, "one point for every region armed since the last");
		regions.Submitted([&] { ++asked; return 11ull; });
		Check(asked == 1, "no point while every region has one");
		Check(Completed(regions, 9).empty(), "not before its point");
		Check(Completed(regions, 10).size() == 2, "at its point, with no further commit");
		Check(tables.use_count() == 1, "nothing holds the tables afterwards");
	}

	void OwnPoint()
	{
		Regions regions;
		regions.Resize(4);
		regions.Arm(2, std::make_shared<int>(1));
		regions.Submitted([] { return 5ull; });
		regions.Arm(0, std::make_shared<int>(2));
		regions.Submitted([] { return 6ull; });
		Check(Completed(regions, 5) == std::vector<int>{ 1 }, "only the older run is done");
		Check(Completed(regions, 6) == std::vector<int>{ 2 }, "then the newer one");
	}

	void CommitsAgain()
	{
		Regions regions;
		regions.Resize(2);
		regions.Arm(0, std::make_shared<int>(1));
		regions.Submitted([] { return 5ull; });
		const auto last = regions.Take(0);
		Check(last && **last == 1, "the run's next commit takes the entry");
		Check(!regions.Take(0), "once");
		Check(!regions.Take(9), "no such region");
		regions.Arm(0, std::make_shared<int>(2));
		Check(Completed(regions, 5).empty(), "the old point does not count for the new run");
		regions.Clear();
		int left = 0;
		regions.ForEach([&](const Held&) { ++left; });
		Check(left == 0, "cleared");
	}
}

int main()
{
	LeavesWithoutAnotherCommit();
	OwnPoint();
	CommitsAgain();
	return failures ? 1 : 0;
}
