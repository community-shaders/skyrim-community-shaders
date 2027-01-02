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

		std::uint32_t Settle(std::uint64_t a_room)
		{
			std::uint32_t runs = 0;
			for (bool changed = true; changed; ++runs) {
				CHECK(runs < 100);
				changed = false;
				const auto cut = CutOf(shares, a_room);
				for (std::size_t i = 0; i < shares.size(); ++i)
					if (const bool keeps = cut.Keeps(shares[i]); keeps != shares[i].has) {
						shares[i].has = keeps;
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
				bytes += shares[i].has ? builtAs[i] : 0;
			return bytes;
		}
	};

	Share New(float a_distance, std::uint64_t a_bytes, std::uint32_t a_index = 0) { return { a_distance, a_bytes, a_bytes, false, a_index }; }
	Share Built(float a_distance, std::uint64_t a_bytes, std::uint32_t a_index = 0) { return { a_distance, a_bytes, a_bytes, true, a_index }; }

	void TestAllFit()
	{
		// One that nobody measured yet, and one larger than half, have room too.
		const auto cut = CutOf({ New(10.0f, 100), New(FLT_MAX, 700) }, 800);
		CHECK(cut.Keeps(New(10.0f, 100)));
		CHECK(cut.Keeps(New(FLT_MAX, 700)));
	}

	void TestNearestStay()
	{
		const std::vector<Share> shares{ Built(300.0f, 40), New(100.0f, 40), Built(400.0f, 40), New(200.0f, 40) };
		const auto cut = CutOf(shares, 100);
		CHECK(!cut.Keeps(shares[0]));
		CHECK(cut.Keeps(shares[1]));
		CHECK(!cut.Keeps(shares[2]));
		CHECK(cut.Keeps(shares[3]));
	}

	void TestEdgeRests()
	{
		// One that comes takes the place of one that is there only when it is clearly nearer.
		const auto comes = [](float a_distance) {
			const std::vector<Share> shares{ Built(50.0f, 40, 0), Built(200.0f, 40, 1), New(a_distance, 40, 2) };
			const auto cut = CutOf(shares, 100);
			CHECK(cut.Keeps(shares[0]) && cut.Keeps(shares[1]) != cut.Keeps(shares[2]));
			return cut.Keeps(shares[2]);
		};
		CHECK(!comes(195.0f));
		CHECK(comes(170.0f));
	}

	void TestEmptyFills()
	{
		// Nothing is there to protect, so the nearest come, however close together all are.
		Pool pool{ { { 101.0f, 1024, 0, false, 0 }, { 100.0f, 1024, 0, false, 1 }, { 102.0f, 1024, 0, false, 2 } }, { 65536, 65536, 65536 } };
		pool.Settle(160 * 1024);
		CHECK(pool.shares[0].has && pool.shares[1].has && !pool.shares[2].has);
	}

	void TestEqualDistances()
	{
		Pool pool{ { New(100.0f, 40, 0), Built(100.0f, 40, 1), Built(100.0f, 40, 2) }, { 40, 40, 40 } };
		pool.Settle(100);
		CHECK(!pool.shares[0].has && pool.shares[1].has && pool.shares[2].has);
		for (auto& share : pool.shares)
			share.has = false;
		pool.Settle(100);
		CHECK(pool.Bytes() == 80);
	}

	void TestLargeOneLeavesOthers()
	{
		const std::vector<Share> shares{ Built(10.0f, 90), New(20.0f, 30), New(30.0f, 30) };
		const auto cut = CutOf(shares, 100);
		CHECK(!cut.Keeps(shares[0]));
		CHECK(cut.Keeps(shares[1]));
		CHECK(cut.Keeps(shares[2]));
	}

	void TestNearestOfAllAlwaysStay()
	{
		// Stand-ins and what the eye is inside of are at 0. They stay even when they alone are too many.
		const std::vector<Share> shares{ New(0.0f, 40, 0), New(0.0f, 40, 1), New(0.0f, 40, 2), Built(5.0f, 1, 3) };
		const auto cut = CutOf(shares, 100);
		CHECK(cut.Keeps(shares[0]) && cut.Keeps(shares[1]) && cut.Keeps(shares[2]));
		CHECK(!cut.Keeps(shares[3]));
	}

	void TestSizesAreGuessed()
	{
		// The known one has 10 bytes a triangle, so the other takes 1000.
		const Share known{ 1.0f, 10, 100 }, unknown{ 2.0f, 100, 0 };
		CHECK(CutOf({ known, unknown }, 1100).Keeps(unknown));
		CHECK(!CutOf({ known, unknown }, 1099).Keeps(unknown));
	}

	void TestSettles()
	{
		std::srand(7);
		for (int round = 0; round < 200; ++round) {
			Pool pool;
			std::uint64_t all = 0;
			for (int i = 0; i < 60; ++i) {
				const std::uint64_t triangles = 1 + std::rand() % 500;
				pool.shares.push_back({ static_cast<float>(1 + std::rand() % 10'000), triangles, 0, false, static_cast<std::uint32_t>(i) });
				pool.builtAs.push_back(triangles * (20 + std::rand() % 200));
				all += pool.builtAs.back();
			}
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
	TestEmptyFills();
	TestEqualDistances();
	TestLargeOneLeavesOthers();
	TestNearestOfAllAlwaysStay();
	TestSizesAreGuessed();
	TestSettles();
	return 0;
}
