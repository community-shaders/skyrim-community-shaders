// The hand-overs round a step's scene table, in every order of their steps: main thread to lane (a cut, SceneSteps.h RunLaneNow), lane to
// readers (Promised) and the two conditions of a sampling job on the frame values' chain (ValuesChain.h).

#include "Features/DrawcallLimitFix/Core/Gpu/SceneSteps.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ValuesChain.h"

#include <ORGModuleServices/Async/InboxQueue.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

namespace
{
	using namespace DCLF;

	std::string g_order;  // the order under test, for a failure's message

	void Require(bool a_holds, const char* a_what)
	{
		if (a_holds)
			return;
		std::fprintf(stderr, "SceneStepsTests: %s (order %s)\n", a_what, g_order.c_str());
		std::fflush(stderr);
		std::abort();
	}

	/**
	* Runs two threads one step at a time. A step ends at the code's Points::At. Bit n of the order says which side takes the n-th step while
	* both can, so the orders 0 to 2^steps-1 are every way the two sides' steps can fall.
	*/
	class Turns
	{
	public:
		static inline thread_local int t_side = -1;

		static void At()
		{
			if (t_side < 0)
				return;
			auto& self = *current;
			const int side = t_side;
			self.back.release();
			self.go[side].acquire();
		}

		/** @brief Runs both sides in order a_order. Returns the turns taken while both could. */
		int Run(std::uint32_t a_order, const std::function<void()>& a_first, const std::function<void()>& a_second)
		{
			current = this;
			std::array<std::thread, 2> threads;
			const std::function<void()>* bodies[2]{ &a_first, &a_second };
			for (int side = 0; side < 2; ++side)
				threads[side] = std::thread([this, side, body = bodies[side]] {
					go[side].acquire();
					t_side = side;
					(*body)();
					done[side] = true;
					back.release();
				});
			int turns = 0;
			while (!done[0] || !done[1]) {
				int side = done[0] ? 1 : 0;
				if (!done[0] && !done[1])
					side = (a_order >> turns++) & 1;
				go[side].release();
				back.acquire();
			}
			for (auto& thread : threads)
				thread.join();
			return turns;
		}

	private:
		static inline Turns* current = nullptr;
		std::binary_semaphore go[2]{ std::binary_semaphore(0), std::binary_semaphore(0) };
		std::binary_semaphore back{ 0 };
		bool done[2]{};
	};

	struct Stepped
	{
		static void At() { Turns::At(); }
	};

	/** @brief a_test(order) returns the turns it used. Every order of a_turns turns is tried, and more turns than that are a test error. */
	void EveryOrder(const char* a_name, int a_turns, const std::function<int(std::uint32_t)>& a_test)
	{
		int most = 0;
		for (std::uint32_t order = 0; order < (1u << a_turns); ++order) {
			g_order = std::string(a_name) + " " + std::to_string(order);
			most = (std::max)(most, a_test(order));
		}
		Require(most <= a_turns, "the test doesn't reach every order: raise its turns");
		std::printf("%s: %u orders, at most %d turns\n", a_name, 1u << a_turns, most);
	}

	// ---- Promised: the lane makes a value, readers are called with it ----

	using Table = ScenePublish::Promised<int, Stepped>;

	void ReaderAndMaker()
	{
		EveryOrder("a reader and the maker", 10, [](std::uint32_t a_order) {
			Table table;
			int calls = 0, seen = 0;
			const int turns = Turns().Run(
				a_order,
				[&] { table.WhenMade([&](const std::shared_ptr<const int>& a_value) {
					++calls;
					seen = a_value ? *a_value : -1;
				}); },
				[&] { table.Make(std::make_shared<const int>(7)); });
			Require(calls == 1, "the reader is called once");
			Require(seen == 7, "the reader sees the value");
			return turns;
		});
	}

	void TwoReadersAndTheMaker()
	{
		// The second reader comes while the first one is being added or called, on either side.
		EveryOrder("two readers", 10, [](std::uint32_t a_order) {
			auto table = std::make_shared<Table>();
			int first = 0, second = 0;
			const int turns = Turns().Run(
				a_order,
				[&] { table->WhenMade([&](const std::shared_ptr<const int>& a_value) { first += *a_value; }); },
				[&] { table->WhenMade([&](const std::shared_ptr<const int>& a_value) { second += *a_value; }); });
			Require(first == 0 && second == 0, "nobody is called before the value is made");
			table->Make(std::make_shared<const int>(3));
			Require(first == 3 && second == 3, "both readers are called once");
			return turns;
		});
	}

	void ReaderDropsThePromise()
	{
		// The reader's job may hold the last reference to its own step.
		auto table = std::make_shared<Table>();
		bool called = false;
		table->WhenMade([&called, held = table](const std::shared_ptr<const int>&) { called = true; });
		table->Make(std::make_shared<const int>(1));
		Require(called, "a reader that holds the promise is called");
		Require(table.use_count() == 1, "a made promise lets go of its readers");
		// Never made: its readers go with it, uncalled.
		auto token = std::make_shared<int>(0);
		{
			Table never;
			never.WhenMade([token](const std::shared_ptr<const int>&) { Require(false, "a promise that isn't made calls nobody"); });
		}
		Require(token.use_count() == 1, "an unmade promise lets go of its readers");
	}

	// ---- RunLaneNow: a cut is always taken, and by this thread when nobody runs the lane ----

	struct Lane
	{
		org::async::SerializedTaskPump pump;
		org::async::InboxQueue<int> cuts;
		std::vector<int> taken;
		std::vector<org::async::SerializedTaskPump::Task> queued;  // the lane's own wakes: no worker comes for them

		Lane()
		{
			pump.Configure(
				[this](org::async::SerializedTaskPump::Task a_task) {
					queued.push_back(std::move(a_task));
					return true;
				},
				[this] {
					Turns::At();
					for (int cut = 0; cuts.TryPop(cut);)
						taken.push_back(cut);
					Turns::At();
				});
		}
		void Send(int a_cut)
		{
			cuts.Push(a_cut);
			Turns::At();
			ScenePublish::RunLaneNow<Stepped>(pump);
		}
	};

	void CutWhileAPassRuns()
	{
		// A pass may look for cuts just before one is sent, and end at any point of the sender's steps.
		EveryOrder("a cut and a running pass", 12, [](std::uint32_t a_order) {
			Lane lane;
			const int turns = Turns().Run(
				a_order, [&] { (void)lane.pump.TryRunInline(); }, [&] { lane.Send(1); });
			Require(lane.taken == std::vector<int>{ 1 }, "the cut is taken once, though no worker runs the lane's wakes");
			return turns;
		});
	}

	void CutWhileAWakeWaits()
	{
		// A wake is queued for a worker that doesn't come: the cut doesn't wait for it.
		Lane lane;
		g_order = "a waiting wake";
		Require(lane.pump.Notify() && lane.queued.size() == 1, "the lane's wake is queued");
		lane.Send(1);
		lane.Send(2);
		Require((lane.taken == std::vector<int>{ 1, 2 }), "both cuts are taken in order without the queued wake");
		auto queued = std::move(lane.queued);
		for (auto& task : queued)
			task();
		Require(lane.taken.size() == 2, "the late wake takes nothing twice");
	}

	void TwoSenders()
	{
		EveryOrder("two senders", 12, [](std::uint32_t a_order) {
			Lane lane;
			const int turns = Turns().Run(
				a_order, [&] { lane.Send(1); }, [&] { lane.Send(2); });
			Require(lane.taken.size() == 2 && lane.taken[0] + lane.taken[1] == 3, "both cuts are taken once");
			return turns;
		});
	}

	// ---- ShareTable: one table for all the cuts that wait ----

	struct Step
	{
		ScenePublish::Promised<int> table;
	};
	struct SharedCut
	{
		bool seal = false;
		std::shared_ptr<Step> step;
		int written = 0;  // the newest write before the cut
	};

	/** @brief Writes, cuts and the lane's tables: a table holds the writes up to the newest one when it is made. */
	struct Sharing
	{
		org::async::InboxQueue<SharedCut> cuts;
		int written = 0;
		struct Table
		{
			bool seal;
			std::size_t cuts;
		};
		std::vector<Table> tables;
		std::vector<int> called;  // the cuts whose readers were called, in order
		int sent = 0;

		void Cut(bool a_seal)
		{
			auto step = std::make_shared<Step>();
			const int write = ++written, number = sent++;
			step->table.WhenMade([this, write, number](const std::shared_ptr<const int>& a_table) {
				Require(a_table && *a_table >= write, "a cut's table holds every write before the cut");
				called.push_back(number);
			});
			cuts.Push({ a_seal, std::move(step), write });
		}
		template <class During>
		bool Make(During&& a_during)
		{
			return ScenePublish::ShareTable(cuts, [&](bool a_seal, const std::vector<SharedCut>& a_cuts) {
				tables.push_back({ a_seal, a_cuts.size() });
				auto table = std::make_shared<const int>(written);
				a_during();
				return table;
			});
		}
	};

	void CutsShareATable()
	{
		// Every mix of seals and takes that waits while the lane is held.
		for (std::size_t count = 1; count <= 5; ++count)
			for (std::uint32_t seals = 0; seals < (1u << count); ++seals) {
				g_order = std::to_string(count) + " cuts, seals " + std::to_string(seals);
				Sharing s;
				for (std::size_t i = 0; i < count; ++i)
					s.Cut((seals >> i & 1) != 0);
				// More cuts come while the table is made: they get the next one.
				Require(s.Make([&] { s.Cut(false); s.Cut(true); }), "the waiting cuts are taken");
				Require(s.tables.size() == 1 && s.tables[0].cuts == count, "one table for all the cuts that waited");
				Require(s.tables[0].seal == (seals != 0), "a seal's table when one of them is a seal");
				Require(s.called.size() == count, "a cut that came meanwhile doesn't get a table older than it");
				Require(s.Make([] {}) && s.tables.size() == 2 && s.tables[1].cuts == 2 && s.tables[1].seal, "the next table is for the cuts that came meanwhile");
				Require(s.called.size() == count + 2 && std::ranges::is_sorted(s.called), "the readers are called in the order of the cuts");
				Require(!s.Make([] {}) && s.tables.size() == 2, "no table without a cut");
			}
		// A lane that takes three cuts' time for each table is never more than one table behind.
		g_order = "a slow lane";
		Sharing s;
		s.Cut(true);
		for (int table = 0; table < 100; ++table) {
			const int before = s.sent;
			(void)s.Make([&] { for (int i = 0; i < 3; ++i) s.Cut(i == 0); });
			Require(static_cast<int>(s.called.size()) == before, "each table serves every cut sent before it was begun");
		}
	}

	// ---- The chain: a sampling job runs when its copy group has started and its table is made, whichever comes last ----

	struct Chain
	{
		ValuesChain chain;
		std::vector<std::pair<std::string, std::uint64_t>> ran;

		auto Job(std::string a_name)
		{
			return [this, a_name](std::uint64_t a_place) { ran.emplace_back(a_name, a_place); };
		}
		bool Ran(std::initializer_list<const char*> a_names) const
		{
			if (ran.size() != a_names.size())
				return false;
			std::size_t i = 0;
			for (const char* name : a_names) {
				if (ran[i].first != name || ran[i].second != i + 1)
					return false;
				++i;
			}
			return true;
		}
	};

	void ChainConditions()
	{
		using Condition = ValuesChain::Condition;
		for (const bool tableFirst : { false, true }) {
			g_order = tableFirst ? "table, then group" : "group, then table";
			Chain c;
			c.chain.PushSampling(1, c.Job("s1"));
			Require(c.ran.empty(), "a pushed sampling job waits");
			Require(c.chain.Meet(1, tableFirst ? Condition::Table : Condition::Group), "the job is on the chain");
			Require(c.ran.empty(), "one condition doesn't start the job");
			Require(c.chain.Meet(1, tableFirst ? Condition::Group : Condition::Table), "the job is still on the chain");
			Require(c.Ran({ "s1" }), "both conditions start the job");
			Require(!c.chain.Meet(1, Condition::Table), "a job that ran is not on the chain");
		}
		{
			g_order = "a later job is ready first";
			Chain c;
			c.chain.PushSampling(1, c.Job("s1"));
			c.chain.PushSampling(2, c.Job("s2"));
			(void)c.chain.Meet(2, Condition::Group);
			(void)c.chain.Meet(2, Condition::Table);
			(void)c.chain.Meet(1, Condition::Group);
			Require(c.ran.empty(), "a job waits behind an older one's table");
			(void)c.chain.Meet(1, Condition::Table);
			Require(c.Ran({ "s1", "s2" }), "they run in kick order");
		}
		{
			g_order = "uploads";
			Chain c;
			c.chain.PushSampling(1, c.Job("s1"));
			c.chain.PushUpload(1, c.Job("u1"));
			c.chain.PushSampling(2, c.Job("s2"));
			c.chain.PushUpload(1, c.Job("u1b"));
			(void)c.chain.Meet(1, Condition::Group);
			Require(c.ran.empty(), "an upload waits for its ticket's table");
			(void)c.chain.Meet(1, Condition::Table);
			Require(c.Ran({ "s1", "u1", "u1b" }), "an older ticket's upload passes a job that waits");
			c.chain.PushUpload(2, c.Job("u2"));
			c.chain.PushUpload(1, c.Job("u1c"));
			Require(c.ran.size() == 3, "uploads keep their order");
			(void)c.chain.Meet(2, Condition::Table);
			(void)c.chain.Meet(2, Condition::Group);
			Require(c.Ran({ "s1", "u1", "u1b", "s2", "u2", "u1c" }), "the rest runs in order");
		}
		{
			g_order = "the table's wait";
			Chain c;
			c.chain.PushSampling(1, c.Job("s1"));
			(void)c.chain.Meet(1, Condition::Table);
			(void)c.chain.Meet(1, Condition::Group);
			Require(c.chain.TakeTableWaits().count == 0, "a table that was there isn't a wait");
			c.chain.PushSampling(2, c.Job("s2"));
			(void)c.chain.Meet(2, Condition::Group);
			(void)c.chain.Meet(2, Condition::Table);
			Require(c.chain.TakeTableWaits().count == 1, "a started group waited for its table");
		}
	}
}

int main()
{
	ReaderAndMaker();
	TwoReadersAndTheMaker();
	ReaderDropsThePromise();
	CutWhileAPassRuns();
	CutWhileAWakeWaits();
	TwoSenders();
	CutsShareATable();
	ChainConditions();
	std::puts("SceneStepsTests passed");
	return 0;
}
