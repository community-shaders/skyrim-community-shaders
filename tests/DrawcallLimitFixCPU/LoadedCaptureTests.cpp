// A capture taken at the load and used at the attach, against hooked writes in every order: WriteStamps, WriteNotes and LoadedTable.
// "LoadedCaptureTests bench" times a write hook's mark.

#include "Features/DrawcallLimitFix/Core/Engine/Capture/LoadedTable.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/WriteNotes.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/WriteStamps.h"

#include <algorithm>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <thread>
#include <vector>

namespace
{
	void Require(bool a_holds, const char* a_what)
	{
		if (a_holds)
			return;
		std::fprintf(stderr, "LoadedCaptureTests: %s\n", a_what);
		std::abort();
	}

	using Stamps = DCLF::WriteStamps<10>;

	// ---- One object, its hooks, a loader and an attach, as steps that a test can put in any order.

	struct Update
	{
		std::uint64_t number;
		int value;
	};
	struct World
	{
		Stamps stamps;
		std::uint64_t sequence = 0;
		int field = 0;
		std::vector<Update> updates;  // as the hooks push them
	};

	enum class Fault
	{
		None,
		NumberBeforeMark,  // the hook takes its number, then marks
		ReadBeforeStamp,   // the loader reads, then copies the counters
		TestBeforeNumber,  // the attach asks Moved, then takes its number
	};

	struct Step
	{
		int actor;
		std::function<void()> run;
	};

	// The hook of one write of a_value.
	std::vector<std::function<void()>> Write(World& a_world, int a_value, Fault a_fault)
	{
		auto update = std::make_shared<Update>();
		const auto store = [&a_world, a_value] { a_world.field = a_value; };
		const auto mark = [&a_world] { a_world.stamps.Mark(&a_world.field); };
		const auto number = [&a_world, update] { *update = { ++a_world.sequence, a_world.field }; };
		const auto push = [&a_world, update] { a_world.updates.push_back(*update); };
		if (a_fault == Fault::NumberBeforeMark)
			return { store, number, mark, push };
		return { store, mark, number, push };
	}

	struct Attach
	{
		Stamps::Stamp stamp;
		int loaded = 0, captured = 0;
		std::uint64_t number = 0;
		bool moved = false;
	};

	// The loader's capture and the attach that uses it or captures again. One after the other, as the engine orders them.
	std::vector<std::function<void()>> LoadThenAttach(World& a_world, Attach& a_attach, Fault a_fault)
	{
		const auto stamp = [&] { a_attach.stamp = a_world.stamps.Of(&a_world.field); };
		const auto read = [&] { a_attach.loaded = a_world.field; };
		const auto number = [&] { a_attach.number = ++a_world.sequence; };
		const auto test = [&] { a_attach.moved = a_world.stamps.Moved(&a_world.field, a_attach.stamp); };
		const auto use = [&] { a_attach.captured = a_attach.moved ? a_world.field : a_attach.loaded; };
		std::vector<std::function<void()>> steps{ stamp, read, number, test, use };
		if (a_fault == Fault::ReadBeforeStamp)
			std::swap(steps[0], steps[1]);
		if (a_fault == Fault::TestBeforeNumber)
			std::swap(steps[2], steps[3]);
		return steps;
	}

	/** @brief What the mirror holds at the end: the attach's capture, then the updates numbered above the attach in push order. */
	int Mirror(const World& a_world, const Attach& a_attach)
	{
		int value = a_attach.captured;
		for (const auto& update : a_world.updates)
			if (update.number > a_attach.number)
				value = update.value;
		return value;
	}

	/** @brief Runs every interleaving of the actors' steps. Returns how many left the mirror wrong. */
	std::size_t WrongOrders(Fault a_fault, int a_writes, std::size_t& a_orders, std::size_t& a_used)
	{
		std::vector<int> schedule(5, 0);
		for (int write = 1; write <= a_writes; ++write)
			schedule.insert(schedule.end(), 4, write);
		std::ranges::sort(schedule);
		std::size_t wrong = 0;
		do {
			World world;
			Attach attach;
			std::vector<std::vector<std::function<void()>>> actors{ LoadThenAttach(world, attach, a_fault) };
			for (int write = 1; write <= a_writes; ++write)
				actors.push_back(Write(world, write, a_fault));
			std::vector<std::size_t> at(actors.size(), 0);
			for (const int actor : schedule)
				actors[actor][at[actor]++]();
			++a_orders;
			a_used += attach.moved ? 0 : 1;
			// Two writers of one field that race each other push in either order, with or without this capture. Only orders whose last store
			// is also the last pushed have one right answer.
			if (!world.updates.empty() && world.updates.back().value != world.field)
				continue;
			wrong += Mirror(world, attach) != world.field;
		} while (std::ranges::next_permutation(schedule).found);
		return wrong;
	}

	void Orders()
	{
		for (int writes = 1; writes <= 2; ++writes) {
			std::size_t orders = 0, used = 0;
			Require(WrongOrders(Fault::None, writes, orders, used) == 0, "an order of store, mark, number and load, number, test loses a write");
			Require(used > 0 && used < orders, "the orders must cover both a used and a refused capture");
			std::printf("%d write(s): %zu orders, the loaded capture used in %zu\n", writes, orders, used);
			for (const auto fault : { Fault::NumberBeforeMark, Fault::ReadBeforeStamp, Fault::TestBeforeNumber })
				Require(WrongOrders(fault, writes, orders, used) > 0, "the test does not find a broken order");
		}
	}

	// ---- The same on real threads. The hook's store is a plain store as the engine's is, so it may sit in the store buffer.
	void Threads()
	{
		constexpr int kRounds = 200'000;
		static DCLF::WriteStamps<> stamps;
		static std::atomic<int> value{ 0 };  // relaxed: a plain mov
		static std::atomic<std::uint64_t> sequence{ 0 };
		static std::uint64_t writeNumber = 0;
		std::barrier start(2), end(2);
		std::thread writer([&] {
			for (int round = 1; round <= kRounds; ++round) {
				start.arrive_and_wait();
				value.store(round, std::memory_order_relaxed);
				stamps.Mark(&value);
				writeNumber = sequence.fetch_add(1, std::memory_order_acq_rel) + 1;
				end.arrive_and_wait();
			}
		});
		int used = 0, replayed = 0;
		for (int round = 1; round <= kRounds; ++round) {
			start.arrive_and_wait();
			// A delay of every length, so the load lands before, inside and after the write.
			for (volatile int wait = round % 256; wait; wait = wait - 1) {}
			const auto stamp = stamps.Of(&value);
			const int loaded = value.load(std::memory_order_relaxed);
			for (volatile int wait = round / 256 % 64; wait; wait = wait - 1) {}
			const auto number = sequence.fetch_add(1, std::memory_order_acq_rel) + 1;
			const bool moved = stamps.Moved(&value, stamp);
			end.arrive_and_wait();
			if (moved)
				continue;
			++used;
			replayed += writeNumber > number;
			Require(loaded == round || writeNumber > number, "a used capture holds the old field and the write is numbered below the attach");
		}
		writer.join();
		Require(replayed > 0, "no round wrote after a load that its attach used");
		std::printf("threads: %d rounds, the loaded capture used in %d, %d of them with the write replayed\n", kRounds, used, replayed);
	}

	void Sharing()
	{
		Stamps stamps;
		int shared = 0;
		// Two loads hold one property: one write refuses both, and a load that starts later is clean.
		const auto first = stamps.Of(&shared), second = stamps.Of(&shared);
		stamps.Mark(&shared);
		const auto later = stamps.Of(&shared);
		Require(stamps.Moved(&shared, first) && stamps.Moved(&shared, second), "a shared property's write must refuse every load that holds it");
		Require(!stamps.Moved(&shared, later), "a load that starts after the write is clean");
		// A child attached below a waiting root marks its parent, which is a key of the waiting root's entry.
		int parent = 0;
		const auto waiting = stamps.Of(&parent);
		stamps.Mark(&parent);
		Require(stamps.Moved(&parent, waiting), "a child edit below a waiting root must refuse its capture");
	}

	struct Entry
	{
		int id = 0;
	};

	void Table()
	{
		DCLF::LoadedTable<Entry> table;
		int a = 0, b = 0, c = 0;
		const auto put = [&](const void* a_root, int a_id, std::uint64_t a_now) { return table.Put(a_root, std::make_unique<Entry>(Entry{ a_id }), a_now, 100); };
		Require(!put(&a, 1, 10) && !put(&b, 2, 20) && !put(&c, 3, 30), "a new root replaces nothing");
		// Attached twice: the first attach takes the entry and the second finds none.
		const auto first = table.Take(&a);
		Require(first && first->id == 1 && !table.Take(&a), "an entry is taken once");
		// Released by age, then its address is another object's: the old entry is gone, and a new load's entry is its own.
		auto aged = table.Expire(20, ~0ull, ~0ull);
		Require(aged.size() == 1 && aged[0]->id == 2 && !table.Take(&b), "age releases the entries up to it, and only those");
		Require(!put(&b, 4, 40) && table.Take(&b)->id == 4, "a reused address finds only its own entry");
		// Built again before any attach: the old entry comes back to be released.
		const auto replaced = put(&c, 5, 50);
		Require(replaced && replaced->id == 3 && table.Size() == 1 && table.Bytes() == 100, "a root built again replaces its entry");
		// Over a limit the oldest go first.
		Require(!put(&a, 6, 60) && !put(&b, 7, 70), "new roots");
		auto over = table.Expire(0, 2, ~0ull);
		Require(over.size() == 1 && over[0]->id == 5, "the oldest entry goes first over the entry limit");
		over = table.Expire(0, ~0ull, 100);
		Require(over.size() == 1 && over[0]->id == 6 && table.Bytes() == 100, "the oldest entry goes first over the byte limit");
		Require(table.Expire(~0ull, ~0ull, ~0ull).size() == 1 && !table.Size() && !table.Bytes(), "a reset empties the table");
	}

	// An attach and the release by age at the same moment: exactly one of them gets the entry.
	void TableRace()
	{
		constexpr int kRounds = 20'000;
		DCLF::LoadedTable<Entry> table;
		int root = 0;
		std::barrier start(2), end(2);
		std::size_t expired = 0;
		std::thread release([&] {
			for (int round = 0; round < kRounds; ++round) {
				start.arrive_and_wait();
				expired = table.Expire(~0ull, ~0ull, ~0ull).size();
				end.arrive_and_wait();
			}
		});
		for (int round = 0; round < kRounds; ++round) {
			(void)table.Put(&root, std::make_unique<Entry>(), 0, 1);
			start.arrive_and_wait();
			const bool taken = table.Take(&root) != nullptr;
			end.arrive_and_wait();
			Require(taken + expired == 1, "an attach and an expiry must not both get an entry, nor neither");
		}
		release.join();
	}

	void Notes()
	{
		using DCLF::NoteKind;
		DCLF::WriteNotes notes;
		int key = 0, other = 0;
		const auto writer = [] { return DCLF::NoteWriter{ 7 }; };
		Require(!notes.Add(&key, NoteKind::Node, 1, writer), "an unwatched key keeps nothing");
		const auto before = notes.Now();
		notes.Watch(&key);
		notes.Watch(&key);
		Require(notes.Covered(&key, NoteKind::Node, 1, before) == 0, "no write yet");
		notes.Add(&key, NoteKind::Node, 0b0110, writer);
		const auto between = notes.Now();
		std::vector<DCLF::WriteNotes::Note> by;
		Require(notes.Covered(&key, NoteKind::Node, 0b1110, before, &by) == 0b0110 && by.size() == 1 && by[0].writer.event == 7,
			"a write covers its own fields and names its hook");
		Require(notes.Covered(&key, NoteKind::Alpha, 0b1110, before) == 0, "a write of another record covers nothing");
		Require(notes.Covered(&key, NoteKind::Node, 0b1110, between) == 0, "a write before the load covers nothing after it");
		notes.Add(&key, NoteKind::Node, 0b0110, writer);
		Require(notes.Covered(&key, NoteKind::Node, 0b1110, between) == 0b0110, "the same write again counts as new");
		Require(notes.Covered(&other, NoteKind::Node, ~0u, 0) == 0, "another object's write covers nothing");
		notes.Unwatch(&key);
		Require(notes.Watched() == 1, "a key shared by two loads stays watched for the second");
		notes.Unwatch(&key);
		Require(notes.Watched() == 0 && !notes.Add(&key, NoteKind::Node, 1, writer), "the last load's release forgets the key");
	}

	// ---- What a mark costs a write hook, and the look-up in a table of keys that it replaces.

	template <class Work>
	double NsEach(std::size_t a_count, Work&& a_work)
	{
		const auto start = std::chrono::steady_clock::now();
		a_work();
		return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / static_cast<double>(a_count);
	}

	void Bench()
	{
		constexpr std::size_t kWrites = 4'000'000;
		std::mt19937_64 random(1);
		// The keys of a minute of play: many writes on few objects, spread over a 1 GB heap.
		std::vector<const void*> keys(20'000);
		for (auto& key : keys)
			key = reinterpret_cast<const void*>(0x10000000000ull + (random() % (1ull << 26)) * 16);
		std::vector<const void*> writes(kWrites);
		for (auto& write : writes)
			write = keys[random() % keys.size()];
		static DCLF::WriteStamps<> stamps;
		const auto mark = NsEach(kWrites, [&] {
			for (const void* key : writes)
				stamps.Mark(key);
		});
		std::printf("mark: %.1f ns\n", mark);
		for (const int threads : { 2, 4, 8 }) {
			const auto shared = NsEach(kWrites, [&] {
				std::vector<std::thread> workers;
				for (int worker = 0; worker < threads; ++worker)
					workers.emplace_back([&, worker] {
						for (std::size_t at = worker; at < writes.size(); at += threads)
							stamps.Mark(writes[at]);
					});
				for (auto& worker : workers)
					worker.join();
			});
			std::printf("mark on %d threads: %.1f ns a mark on each\n", threads, shared * threads);
		}
		const auto test = NsEach(kWrites, [&] {
			std::uint32_t moved = 0;
			for (const void* key : writes)
				moved += stamps.Moved(key, {});
			static volatile std::uint32_t sink;
			sink = moved;
		});
		std::printf("test of one key at the attach: %.1f ns\n", test);
		for (const std::size_t held : { std::size_t{ 0 }, std::size_t{ 60'000 } }) {
			DCLF::WriteNotes notes;
			for (std::size_t key = 0; key < held; ++key)
				notes.Watch(reinterpret_cast<const void*>(0x20000000000ull + key * 256));
			const auto look = NsEach(kWrites, [&] {
				for (const void* key : writes)
					notes.Add(key, DCLF::NoteKind::Node, 1, [] { return DCLF::NoteWriter{}; });
			});
			std::printf("look-up in a locked table of %zu keys: %.1f ns\n", held, look);
		}
	}
}

int main(int a_count, char** a_args)
{
	if (a_count > 1 && std::strcmp(a_args[1], "bench") == 0) {
		Bench();
		return 0;
	}
	Orders();
	Threads();
	Sharing();
	Table();
	TableRace();
	Notes();
	std::puts("LoadedCaptureTests: ok");
	return 0;
}
