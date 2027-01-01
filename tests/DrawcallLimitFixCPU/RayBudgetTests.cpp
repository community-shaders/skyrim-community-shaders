// The ray scene's budget keeps the nearest structures that fit together, whatever order they came in, and rests while nothing moves.
#include "Check.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayBudget.h"

#include <algorithm>
#include <cfloat>
#include <cstdlib>
#include <vector>

namespace
{
	using namespace DCLF::Features::RayScene;

	/** @brief One run after another: those the cut leaves out go, then those it takes are built, until nothing changes. */
	struct Pool
	{
		std::vector<Share> shares;           // as known: no bytes before a build
		std::vector<std::uint64_t> builtAs;  // what a build finds
		std::vector<bool> has = std::vector<bool>(shares.size(), false);

		std::uint32_t Settle(std::uint64_t a_room)
		{
			std::uint32_t runs = 0;
			for (bool changed = true; changed; ++runs) {
				CHECK(runs < 100);
				changed = false;
				const auto cut = CutOf(shares, a_room);
				for (std::size_t i = 0; i < shares.size(); ++i)
					if (const bool keeps = cut.Keeps(shares[i], has[i]); keeps != has[i]) {
						has[i] = keeps;
						if (keeps)
							shares[i].bytes = builtAs[i];
						changed = true;
					}
			}
			return runs;
		}
		std::uint64_t Bytes() const
		{
			std::uint64_t bytes = 0;
			for (std::size_t i = 0; i < shares.size(); ++i)
				bytes += has[i] ? builtAs[i] : 0;
			return bytes;
		}
	};

	Share At(float a_distance, std::uint64_t a_bytes) { return { a_distance, a_bytes, a_bytes }; }

	void TestAllFit()
	{
		// One that nobody measured yet, and one larger than half, have room too.
		const auto cut = CutOf({ At(10.0f, 100), At(FLT_MAX, 700) }, 800);
		CHECK(cut.Keeps(At(10.0f, 100), false));
		CHECK(cut.Keeps(At(FLT_MAX, 700), false));
	}

	void TestNearestStay()
	{
		const std::vector<Share> shares{ At(300.0f, 40), At(100.0f, 40), At(400.0f, 40), At(200.0f, 40) };
		const auto cut = CutOf(shares, 100);
		CHECK(!cut.Keeps(shares[0], true));
		CHECK(cut.Keeps(shares[1], false));
		CHECK(!cut.Keeps(shares[2], true));
		CHECK(cut.Keeps(shares[3], false));
	}

	void TestEdgeRests()
	{
		const auto cut = CutOf({ At(50.0f, 40), At(100.0f, 40), At(200.0f, 40) }, 100);
		CHECK(cut.distance == 200.0f);
		// Just inside, one that is there stays and one that is not does not come.
		CHECK(cut.Keeps(At(195.0f, 10), true));
		CHECK(!cut.Keeps(At(195.0f, 10), false));
		CHECK(cut.Keeps(At(170.0f, 10), false));
	}

	void TestLargeOneLeavesOthers()
	{
		const std::vector<Share> shares{ At(10.0f, 90), At(20.0f, 30), At(30.0f, 30) };
		const auto cut = CutOf(shares, 100);
		CHECK(!cut.Keeps(shares[0], true));
		CHECK(cut.Keeps(shares[1], false));
		CHECK(cut.Keeps(shares[2], false));
	}

	void TestNearestOfAllAlwaysStay()
	{
		// Stand-ins and what the eye is inside of are at 0. They stay even when they alone are too many.
		const auto cut = CutOf({ At(0.0f, 40), At(0.0f, 40), At(0.0f, 40), At(5.0f, 1) }, 100);
		CHECK(cut.distance == 0.0f);
		CHECK(cut.Keeps(At(0.0f, 40), false));
		CHECK(!cut.Keeps(At(5.0f, 1), true));
	}

	void TestSizesAreGuessed()
	{
		// The known one has 10 bytes a triangle, so the other takes 1000.
		const Share known{ 1.0f, 10, 100 }, unknown{ 2.0f, 100, 0 };
		CHECK(CutOf({ known, unknown }, 1100).Keeps(unknown, false));
		CHECK(!CutOf({ known, unknown }, 1099).Keeps(unknown, false));
	}

	void TestSettles()
	{
		std::srand(7);
		for (int round = 0; round < 200; ++round) {
			Pool pool;
			std::uint64_t all = 0;
			for (int i = 0; i < 60; ++i) {
				const std::uint64_t triangles = 1 + std::rand() % 500;
				pool.shares.push_back({ static_cast<float>(1 + std::rand() % 10'000), triangles, 0 });
				pool.builtAs.push_back(triangles * (20 + std::rand() % 200));
				all += pool.builtAs.back();
			}
			pool.has.assign(pool.shares.size(), false);
			const std::uint64_t room = all / 3;
			pool.Settle(room);
			CHECK(pool.Bytes() <= room);
			// At rest nothing changes: the first run finds nothing to do.
			CHECK(pool.Settle(room) == 1);
			// The eye moves on. What is kept still fits.
			for (auto& share : pool.shares)
				share.distance = std::max(1.0f, share.distance + static_cast<float>(std::rand() % 2000 - 1000));
			pool.Settle(room);
			CHECK(pool.Bytes() <= room);
		}
	}
}

int main()
{
	TestAllFit();
	TestNearestStay();
	TestEdgeRests();
	TestLargeOneLeavesOthers();
	TestNearestOfAllAlwaysStay();
	TestSizesAreGuessed();
	TestSettles();
	return 0;
}
