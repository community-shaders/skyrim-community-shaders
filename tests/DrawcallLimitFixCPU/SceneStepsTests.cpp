// The hand-overs around a step's scene table, in every order of their steps: a cut from the main thread to the lane (RunLaneNow), the lane to
// the cuts' readers (ShareTable), the sampling jobs on the frame values' chain (ValuesChain.h), and what a job finds in its values (SceneValues.h).
#include "Check.h"
#include "SceneRenderer/Gpu/SceneSteps.h"
#include "SceneRenderer/Gpu/SceneValues.h"
#include "SceneRenderer/Gpu/ValuesChain.h"

#include <ORGModuleServices/Async/InboxQueue.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <semaphore>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace
{
	using namespace SceneRenderer;

	/** @brief Runs two threads one step at a time, up to the code's Points::At. Bit n of the order says which side takes the n-th step. */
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

		/** @brief Returns the turns taken while both sides could. */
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

	/** @brief a_test(order) returns the turns it used. More than a_turns are a test error. */
	void EveryOrder(const char* a_name, int a_turns, const std::function<int(std::uint32_t)>& a_test)
	{
		int most = 0;
		for (std::uint32_t order = 0; order < (1u << a_turns); ++order) {
			g_case = std::string(a_name) + " " + std::to_string(order);
			most = (std::max)(most, a_test(order));
		}
		Require(most <= a_turns, "the test doesn't reach every order: raise its turns");
		std::printf("%s: %u orders, at most %d turns\n", a_name, 1u << a_turns, most);
	}

	// ---- RunLaneNow: a cut is always taken, and by this thread when nobody runs the lane ----

	struct Lane
	{
		org::async::SerializedTaskPump pump;
		org::async::InboxQueue<int> cuts;
		std::vector<int> taken;
		std::vector<org::async::SerializedTaskPump::Task> queued;  // the lane's own wakes, which no worker takes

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
			ScenePublish::RunLaneNow<Turns>(pump);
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
		Lane lane;
		g_case = "a waiting wake";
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

	struct SharedCut
	{
		std::vector<std::function<void(const std::shared_ptr<const int>&)>> readers;
		int written = 0;  // the newest write before the cut
	};

	/** @brief A table holds the writes up to the newest one when it is made. */
	struct Sharing
	{
		org::async::InboxQueue<SharedCut> cuts;
		int written = 0;
		std::vector<std::size_t> tables;  // by table, its cuts
		std::vector<int> called;          // the cuts whose readers were called, in order
		int sent = 0;

		void Cut()
		{
			const int write = ++written, number = sent++;
			SharedCut cut{ {}, write };
			// The second one of a cut comes after the first.
			for (int reader = 0; reader < 2; ++reader)
				cut.readers.push_back([this, write, number, reader](const std::shared_ptr<const int>& a_table) {
					Require(a_table && *a_table >= write, "a cut's table holds every write before the cut");
					if (reader)
						Require(!called.empty() && called.back() == number, "a cut's readers are called in their order");
					else
						called.push_back(number);
				});
			cuts.Push(std::move(cut));
		}
		template <class During>
		bool Make(During&& a_during)
		{
			return ScenePublish::ShareTable(cuts, [&](const std::vector<SharedCut>& a_cuts) {
				tables.push_back(a_cuts.size());
				auto table = std::make_shared<const int>(written);
				a_during();
				return table;
			});
		}
	};

	void CutsShareATable()
	{
		for (std::size_t count = 1; count <= 5; ++count) {
			g_case = std::to_string(count) + " cuts";
			Sharing s;
			for (std::size_t i = 0; i < count; ++i)
				s.Cut();
			// More cuts come while the table is made.
			Require(s.Make([&] { s.Cut(); s.Cut(); }), "the waiting cuts are taken");
			Require(s.tables.size() == 1 && s.tables[0] == count, "one table for all the cuts that waited");
			Require(s.called.size() == count, "a cut that came meanwhile doesn't get a table older than it");
			Require(s.Make([] {}) && s.tables.size() == 2 && s.tables[1] == 2, "the next table is for the cuts that came meanwhile");
			Require(s.called.size() == count + 2 && std::ranges::is_sorted(s.called), "the readers are called in the order of the cuts");
			Require(!s.Make([] {}) && s.tables.size() == 2, "no table without a cut");
		}
		g_case = "a slow lane";
		Sharing s;
		s.Cut();
		for (int table = 0; table < 100; ++table) {
			const int before = s.sent;
			(void)s.Make([&] { for (int i = 0; i < 3; ++i) s.Cut(); });
			Require(static_cast<int>(s.called.size()) == before, "each table serves every cut sent before it was begun");
		}
	}

	// ---- The chain: a sampling job runs once its table is made ----

	struct Chain
	{
		ValuesChain chain;
		std::vector<std::string> ran;
		std::size_t ended = 0;

		auto Job(std::string a_name)
		{
			return [this, a_name] {
				Require(ran.size() == ended, "a job starts while another runs");
				ran.push_back(a_name);
			};
		}
		/** @brief Ends the jobs that run until none does. */
		void Finish()
		{
			while (ended < ran.size()) {
				++ended;
				chain.End();
			}
		}
		bool Ran(std::initializer_list<const char*> a_names)
		{
			Finish();
			return std::ranges::equal(ran, a_names, [](const std::string& a_ran, const char* a_name) { return a_ran == a_name; });
		}
	};

	void ChainOrder()
	{
		{
			g_case = "a table";
			Chain c;
			c.chain.PushSampling(1, c.Job("s1"));
			Require(c.ran.empty(), "a pushed sampling job waits");
			Require(c.chain.Ready(1), "the job is on the chain");
			Require(c.Ran({ "s1" }), "its table starts the job");
			Require(!c.chain.Ready(1), "a job that ran is not on the chain");
		}
		{
			g_case = "a later job is ready first";
			Chain c;
			c.chain.PushSampling(1, c.Job("s1"));
			c.chain.PushSampling(2, c.Job("s2"));
			(void)c.chain.Ready(2);
			Require(c.ran.empty(), "a job waits behind an older one's table");
			(void)c.chain.Ready(1);
			Require(c.Ran({ "s1", "s2" }), "they run in kick order");
		}
		{
			g_case = "one at a time";
			Chain c;
			c.chain.PushUpload(0, c.Job("u1"));
			c.chain.PushSampling(1, c.Job("s1"));
			c.chain.PushUpload(0, c.Job("u2"));
			(void)c.chain.Ready(1);
			Require(c.ran.size() == 1, "a job starts only once the one before it ended");
			Require(c.Ran({ "u1", "u2", "s1" }), "the job that waited follows what passed it");
		}
		{
			g_case = "uploads";
			Chain c;
			c.chain.PushSampling(1, c.Job("s1"));
			c.chain.PushUpload(1, c.Job("u1"));
			c.chain.PushSampling(2, c.Job("s2"));
			c.chain.PushUpload(1, c.Job("u1b"));
			Require(c.ran.empty(), "an upload waits for its ticket's table");
			(void)c.chain.Ready(1);
			Require(c.Ran({ "s1", "u1", "u1b" }), "an older ticket's upload passes a job that waits");
			c.chain.PushUpload(2, c.Job("u2"));
			c.chain.PushUpload(1, c.Job("u1c"));
			Require(c.ran.size() == 3, "uploads keep their order");
			(void)c.chain.Ready(2);
			Require(c.Ran({ "s1", "u1", "u1b", "s2", "u2", "u1c" }), "the rest runs in order");
		}
	}

	// ---- The values a job reads ----

	using Values = ScenePublish::KeyedValues<int, std::string>;
	using Copies = ScenePublish::ValueCopies<Values, Turns>;
	const void* Key(std::size_t a_n)
	{
		static const std::array<char, 64> keys{};
		return &keys[a_n];
	}

	/** @brief A version never changes under its reader, and each is what was written up to it. */
	void ValuesAtRandom()
	{
		g_case = "random";
		std::mt19937 random(7);
		ScenePublish::ValueCopies<Values> copies;
		std::map<const void*, int> numbers;
		std::map<const void*, std::string> texts;
		struct Held
		{
			ScenePublish::ValueCopies<Values>::Sealed values;
			std::map<const void*, int> numbers;
			std::map<const void*, std::string> texts;
		};
		std::vector<Held> held;
		const auto same = [](const auto& a_map, const auto& a_expected) {
			return a_map.size() == a_expected.size() && std::ranges::all_of(a_expected, [&](const auto& a_one) {
				const auto it = a_map.find(a_one.first);
				return it != a_map.end() && it->second.value == a_one.second;
			});
		};
		for (int cut = 1; cut <= 20000; ++cut) {
			std::set<const void*> written[2];
			for (auto writes = random() % 4; writes; --writes) {
				const void* key = Key(random() % 64);
				const int value = static_cast<int>(random() % 1000);
				if (random() % 2) {
					if (random() % 3) {
						copies.Write<0>(key, numbers[key] = value);
						written[0].insert(key);
					} else {
						if (numbers.erase(key))
							written[0].insert(key);
						copies.Remove<0>(key);
					}
				} else {
					copies.Write<1>(key, texts[key] = std::to_string(value));
					written[1].insert(key);
				}
			}
			Require(copies.Changed() == !(written[0].empty() && written[1].empty()), "whether something was written");
			auto sealed = copies.Seal();
			for (std::size_t kind = 0; kind < 2; ++kind)
				Require(std::set(sealed.changes->keys[kind].begin(), sealed.changes->keys[kind].end()) == written[kind], "a version's changes aren't what was written");
			held.push_back({ std::move(sealed.values), numbers, texts });
			Require(copies.Number() == static_cast<std::uint64_t>(cut), "a version's number");
			// Some are kept past what the owner remembers of the changes.
			while (held.size() > 1 + random() % 4) {
				const auto at = random() % 50 ? held.size() / 2 : 0;
				held.erase(held.begin() + static_cast<std::ptrdiff_t>(at));
			}
			for (const auto& version : held)
				Require(same(std::get<0>(version.values->maps), version.numbers) && same(std::get<1>(version.values->maps), version.texts), "a version isn't what was written up to it");
		}
		Require(copies.Copies() <= 6, "copies are made though some are free");
		Require(copies.wholes > 0, "no reader was slow enough to test a whole copy");
	}

	void UnusedCopiesGo()
	{
		g_case = "unused copies";
		ScenePublish::ValueCopies<Values> copies;
		std::vector<ScenePublish::ValueCopies<Values>::Sealed> held;
		const auto write = [&](int a_value) {
			copies.Write<0>(Key(0), a_value);
			return copies.Seal().values;
		};
		for (int value = 0; value < 8; ++value)
			held.push_back(write(value));
		Require(copies.Copies() == 8, "a copy for each version that is held");
		held.clear();
		for (int value = 0; value < 200; ++value)
			(void)write(value);
		Require(copies.Copies() == 2, "copies stay that nobody uses");
	}

	void ReaderLetsGoOfValues()
	{
		EveryOrder("a reader of values and their owner", 12, [](std::uint32_t a_order) {
			Copies copies;
			const auto write = [&](int a_value) {
				copies.Write<0>(Key(0), a_value);
				return copies.Seal().values;
			};
			auto first = write(1);
			(void)write(2);
			int seen = 0, again = 0;
			const int turns = Turns().Run(
				a_order,
				[&] {
					seen = *first->Find<0>(Key(0));
					Turns::At();
					again = *first->Find<0>(Key(0));
					first.reset();
				},
				[&] {
					for (int value = 3; value <= 5; ++value)
						(void)write(value);
				});
			Require(seen == 1 && again == 1, "a version changed under its reader");
			Require(*copies.Written().Find<0>(Key(0)) == 5, "a copy that is used again isn't the newest");
			return turns;
		});
	}

	/** @brief What the engine's hooks write, with their locks left out: one thread at a time runs. */
	struct Written
	{
		std::vector<std::pair<int, int>> writes;  // key and value, not in a version yet
		ScenePublish::ValueCopies<Values> copies;
		ScenePublish::ValueCopies<Values>::Sealed values;
		std::shared_ptr<const Values::Changes> changes;
		/** @brief The lane at a cut. */
		void Cut()
		{
			for (const auto& [key, value] : std::exchange(writes, {}))
				copies.Write<0>(Key(static_cast<std::size_t>(key)), value);
			const auto version = copies.Seal();
			values = version.values, changes = version.changes;
		}
	};

	/** @brief An object moves and stops while jobs run, and its row ends where it stopped: a job samples it by what changed in its values. */
	void RowsFollowTheirValues()
	{
		EveryOrder("due by the values' changes", 10, [](std::uint32_t a_order) {
			Written written;
			written.writes.emplace_back(1, 10);
			written.Cut();
			int row = 0;
			std::uint64_t seen = 0;
			const auto job = [&] {
				const auto sample = [&] { row = *written.values->Find<0>(Key(1)); };
				ScenePublish::SinceSeen(
					written.copies.Number(), seen, *written.changes, [&](const Values::Changes& a_changes) { if (!a_changes.Empty()) sample(); }, sample);
			};
			job();
			const int turns = Turns().Run(
				a_order,
				[&] {
					for (const int value : { 11, 12 }) {
						written.writes.emplace_back(1, value);
						Turns::At();
					}
				},
				[&] {
					for (int n = 0; n < 2; ++n) {
						written.Cut();
						Turns::At();
						job();
						Turns::At();
					}
				});
			written.Cut();
			job();
			Require(row == 12, "a row stays at an old value");
			return turns;
		});
		g_case = "a missed version";
		std::uint64_t seen = 3;
		int all = 0, some = 0;
		const auto since = [&](std::uint64_t a_number) { ScenePublish::SinceSeen(a_number, seen, 0, [&](int) { ++some; }, [&] { ++all; }); };
		since(3);
		Require(!all && !some, "the same version again");
		since(4);
		Require(!all && some == 1, "the next version");
		since(6);
		Require(all == 1 && some == 1, "a version that was missed");
	}

}

int main()
{
	ValuesAtRandom();
	UnusedCopiesGo();
	ReaderLetsGoOfValues();
	RowsFollowTheirValues();
	CutWhileAPassRuns();
	CutWhileAWakeWaits();
	TwoSenders();
	CutsShareATable();
	ChainOrder();
}
