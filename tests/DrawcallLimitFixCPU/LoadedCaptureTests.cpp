// A capture taken at the load and used at the attach, against hooked writes in every order: WriteStamps and LoadedTable.
#include "Check.h"
#include "Fibers.h"
#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedKeys.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedTable.h"
#include "SceneRenderer/EngineAccess/Capture/WriteStamps.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <thread>
#include <vector>

namespace
{
	using Stamps = SceneRenderer::WriteStamps<10>;

	// ---- One object, its hooks, a loader and an attach. All run the plugin's steps (LoadedKeys.h, ChangeOrder.h).

	/** @brief Stops the loader and the attach before each of their steps, where the hooks' steps that a schedule puts there run. */
	class Stops
	{
	public:
		using Steps = std::vector<std::function<void()>>;
		/** @brief a_schedule names the actor of each step: 0 for the loader and then the attach, n for a_hooks[n - 1]. */
		Stops(const std::vector<int>& a_schedule, std::vector<Steps> a_hooks) :
			schedule(a_schedule), hooks(std::move(a_hooks)), done(hooks.size(), 0) {}
		/** @brief Before a step of the loader or the attach. */
		void operator()()
		{
			while (at < schedule.size() && schedule[at])
				Hook();
			if (at < schedule.size())
				++at;
		}
		/** @brief After the attach. */
		void Rest()
		{
			while (at < schedule.size())
				if (schedule[at])
					Hook();
				else
					++at;
		}

	private:
		void Hook()
		{
			const auto hook = static_cast<std::size_t>(schedule[at++] - 1);
			hooks[hook][done[hook]++]();
		}
		const std::vector<int>& schedule;
		std::vector<Steps> hooks;
		std::vector<std::size_t> done;
		std::size_t at = 0;
	};

	/** @brief A hook's write on its own fiber. Each call goes on to the write's next Stop, or to its end. Then the next call starts it again. */
	class Writer
	{
	public:
		Writer(Fibers& a_fibers, std::function<void()> a_write) :
			fibers(a_fibers), write(std::move(a_write)), thread(a_fibers.Start([this] {
				while (!over) {
					write();
					fibers.Stop();
				}
			})) {}
		Writer(const Writer&) = delete;
		Writer& operator=(const Writer&) = delete;
		/** @brief No write may be half done. */
		~Writer()
		{
			over = true;
			fibers.Resume(thread);
		}
		void operator()() { fibers.Resume(thread); }

	private:
		Fibers& fibers;
		std::function<void()> write;
		bool over = false;
		Fibers::Thread& thread;
	};
	struct NoHold
	{};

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

	constexpr int kWriteSteps = 4;
	/** @brief The hook of one write of a_value. It stops after the store, the mark and the read. */
	void Write(Fibers& a_fibers, World& a_world, int a_value, Fault a_fault)
	{
		const auto mark = [&] {
			a_world.stamps.Mark(&a_world.field);
			a_fibers.Stop();
		};
		a_world.field = a_value;
		a_fibers.Stop();
		SceneRenderer::ChangeOrder::PushWrite<NoHold>(
			[&] {
				if (a_fault != Fault::NumberBeforeMark)
					mark();
			},
			[&] { return ++a_world.sequence; },
			[&] {
				const int read = a_world.field;
				a_fibers.Stop();
				return read;
			},
			[&](int a_read, std::uint64_t a_number) {
				if (a_fault == Fault::NumberBeforeMark)
					mark();
				a_world.updates.push_back({ a_number, a_read });
			});
	}

	struct Attach
	{
		int captured = 0;
		std::uint64_t number = 0;
		bool moved = false;
	};

	// One after the other, as the engine orders them.
	Attach LoadThenAttach(World& a_world, Fault a_fault, Stops& a_stop)
	{
		struct Uses
		{
			bool Changed(std::size_t) const { return false; }
			bool Root() const { return true; }
			void Alpha(std::uint32_t) const {}
			void Property(std::uint32_t) const {}
			void Material(std::size_t) const {}
		} uses;
		SceneRenderer::LoadedKeys<Stamps> keys;
		int loaded = 0;
		const auto read = [&] {
			a_stop();
			loaded = a_world.field;
		};
		if (a_fault == Fault::ReadBeforeStamp)
			read();
		SceneRenderer::StampThenRead(
			[&] {
				a_stop();
				keys.structure.push_back({ &a_world.field, a_world.stamps.Of(&a_world.field) });
			},
			[&] {
				if (a_fault != Fault::ReadBeforeStamp)
					read();
			});
		Attach attach;
		const auto number = [&] {
			a_stop();
			attach.number = ++a_world.sequence;
		};
		if (a_fault != Fault::TestBeforeNumber)
			number();
		a_stop();
		attach.moved = !SceneRenderer::UseLoaded(a_world.stamps, keys, uses);
		if (a_fault == Fault::TestBeforeNumber)
			number();
		a_stop();
		attach.captured = attach.moved ? a_world.field : loaded;
		return attach;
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

	std::size_t WrongOrders(Fault a_fault, int a_writes, std::size_t& a_orders, std::size_t& a_used)
	{
		std::vector<int> schedule(5, 0);
		for (int write = 1; write <= a_writes; ++write)
			schedule.insert(schedule.end(), kWriteSteps, write);
		std::ranges::sort(schedule);
		std::size_t wrong = 0;
		std::optional<World> held;
		Fibers fibers(0, 1);
		std::vector<std::unique_ptr<Writer>> writers;
		std::vector<Stops::Steps> hooks;
		for (int write = 1; write <= a_writes; ++write) {
			writers.push_back(std::make_unique<Writer>(fibers, [&, write] { Write(fibers, *held, write, a_fault); }));
			hooks.emplace_back(kWriteSteps, std::ref(*writers.back()));
		}
		do {
			auto& world = held.emplace();
			Stops stop(schedule, hooks);
			const auto attach = LoadThenAttach(world, a_fault, stop);
			stop.Rest();
			++a_orders;
			a_used += attach.moved ? 0 : 1;
			// Two writers that race on one field push in either order. Only orders whose last store is also pushed last have one right answer.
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

	// ---- On real threads. The hook's store is plain, as the engine's is, so it may sit in the store buffer.
	void Threads()
	{
		constexpr int kRounds = 200'000;
		static SceneRenderer::WriteStamps<> stamps;
		static std::atomic<int> value{ 0 };  // relaxed: a plain mov
		static std::atomic<std::uint64_t> sequence{ 0 };
		static std::uint64_t writeNumber = 0;
		std::barrier start(2), end(2);
		// In some rounds the write waits for the attach, so that the replay of a write that comes late is always among them. The others race.
		std::atomic<int> attached{ 0 };
		const auto waits = [](int a_round) { return a_round % 64 == 0; };
		std::thread writer([&] {
			for (int round = 1; round <= kRounds; ++round) {
				start.arrive_and_wait();
				if (waits(round))
					for (int seen = attached.load(); seen != round; seen = attached.load())
						attached.wait(seen);
				value.store(round, std::memory_order_relaxed);
				SceneRenderer::ChangeOrder::PushWrite<NoHold>([] { stamps.Mark(&value); }, [] { return sequence.fetch_add(1, std::memory_order_acq_rel) + 1; },
					[] { return value.load(std::memory_order_relaxed); }, [](int, std::uint64_t a_number) { writeNumber = a_number; });
				end.arrive_and_wait();
			}
		});
		int used = 0, replayed = 0;
		for (int round = 1; round <= kRounds; ++round) {
			start.arrive_and_wait();
			// So the load lands before, inside and after the write.
			for (volatile int wait = round % 256; wait; wait = wait - 1) {}
			const auto stamp = stamps.Of(&value);
			const int loaded = value.load(std::memory_order_relaxed);
			for (volatile int wait = round / 256 % 64; wait; wait = wait - 1) {}
			const auto number = sequence.fetch_add(1, std::memory_order_acq_rel) + 1;
			const bool moved = stamps.Moved(&value, stamp);
			if (waits(round)) {
				attached.store(round);
				attached.notify_one();
			}
			end.arrive_and_wait();
			Require(!waits(round) || !moved, "a capture that no write touched is refused");
			if (moved)
				continue;
			++used;
			replayed += writeNumber > number;
			Require(loaded == round || writeNumber > number, "a used capture holds the old field and the write is numbered below the attach");
		}
		writer.join();
		std::printf("threads: %d rounds, the loaded capture used in %d, %d of them with the write replayed\n", kRounds, used, replayed);
	}

	void Sharing()
	{
		Stamps stamps;
		int shared = 0;
		// One write refuses both loads, and a later one is clean.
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

	// ---- A property that names one of two materials, and the attach that reads again only what moved.

	enum class RepairFault
	{
		None,
		KeepsMaterial,     // the attach reads the property's old material again, not the one it names now
		ReadBeforeNumber,  // what moved is read again before the attach has its number
	};
	struct MaterialCapture
	{
		std::uint64_t number;
		int material, value;
	};
	struct SharedWorld
	{
		Stamps stamps;
		std::uint64_t sequence = 0;
		// The property's material, then the two materials' fields. 16 bytes apart, as engine objects are at least: a counter belongs to a
		// 16 byte block.
		int cells[12]{ 0, 0, 0, 0, 10, 0, 0, 0, 20, 0, 0, 0 };
		std::vector<MaterialCapture> captures;  // the materials' queue
		std::vector<Update> names;              // the property's updates
		std::uint64_t attached = 0;             // the attach's number

		int& Named() { return cells[0]; }
		int& Value(int a_material) { return cells[4 + a_material * 4]; }
	};
	// The loader and the attach have at most this many steps.
	constexpr std::size_t kSharedSteps = 7;

	/** @brief Returns the material that the attach's record names. a_whole: nothing was read again. */
	int SharedLoadThenAttach(SharedWorld& a_world, RepairFault a_fault, Stops& a_stop, bool& a_whole)
	{
		SceneRenderer::LoadedKeys<Stamps> keys;
		int named = 0, value = 0;
		// A property's record and its material's, as the load and a repair read them.
		const auto read = [&](bool a_keepsMaterial, Stamps::Stamp& a_stamp) {
			a_stop();
			if (!a_keepsMaterial)
				named = a_world.Named();
			SceneRenderer::StampThenRead([&] { a_stamp = a_world.stamps.Of(&a_world.Value(named)); }, [&] {
				a_stop();
				value = a_world.Value(named); });
		};
		SceneRenderer::StampThenRead(
			[&] {
				a_stop();
				keys.properties.push_back({ { &a_world.Named(), a_world.stamps.Of(&a_world.Named()) }, 0 });
			},
			[&] {
				Stamps::Stamp stamp;
				read(false, stamp);
				keys.materials.push_back({ &a_world.Value(named), stamp });
			});

		struct Uses
		{
			const std::function<void()> again;
			bool whole = true;
			bool Changed(std::size_t) const { return false; }
			bool Root() const { return true; }
			void Alpha(std::uint32_t) const {}
			void Property(std::uint32_t)
			{
				whole = false;
				again();
			}
			void Material(std::size_t) const {}
		} uses{ [&] {
			Stamps::Stamp stamp;
			read(a_fault == RepairFault::KeepsMaterial, stamp);
		} };
		std::uint64_t number = 0;
		const auto take = [&] {
			a_stop();
			number = ++a_world.sequence;
		};
		if (a_fault != RepairFault::ReadBeforeNumber)
			take();
		a_stop();
		(void)SceneRenderer::UseLoaded(a_world.stamps, keys, uses);
		if (a_fault == RepairFault::ReadBeforeNumber)
			take();
		// The one capture is either the load's or the repair's.
		a_world.captures.push_back({ number, named, value });
		a_world.attached = number;
		a_whole = uses.whole;
		return named;
	}

	std::size_t WrongSharedOrders(RepairFault a_fault, int a_written, std::size_t& a_orders, std::size_t& a_whole)
	{
		std::size_t wrong = 0;
		std::vector<int> schedule(kSharedSteps, 0);
		constexpr int kSwapSteps = 4, kMaterialSteps = 3;
		schedule.insert(schedule.end(), kSwapSteps, 1);
		schedule.insert(schedule.end(), kMaterialSteps, 2);
		std::optional<SharedWorld> held;
		Fibers fibers(0, 1);
		const auto push = [&](int a_material) { held->captures.push_back({ ++held->sequence, a_material, held->Value(a_material) }); };
		// The swap's hook pushes the new material's capture before the update that names it.
		Writer swap(fibers, [&] {
			auto& world = *held;
			world.Named() = 1;
			fibers.Stop();
			push(1);
			fibers.Stop();
			SceneRenderer::ChangeOrder::PushWrite<NoHold>(
				[&] {
					world.stamps.Mark(&world.Named());
					fibers.Stop();
				},
				[&] { return ++world.sequence; }, [&] { return world.Named(); }, [&](int a_name, std::uint64_t a_number) { world.names.push_back({ a_number, a_name }); });
		});
		Writer material(fibers, [&] {
			held->Value(a_written) = 99;
			fibers.Stop();
			held->stamps.Mark(&held->Value(a_written));
			fibers.Stop();
			push(a_written);
		});
		const std::vector<Stops::Steps> hooks{ Stops::Steps(kSwapSteps, std::ref(swap)), Stops::Steps(kMaterialSteps, std::ref(material)) };
		do {
			auto& world = held.emplace();
			Stops stop(schedule, hooks);
			bool whole = false;
			int name = SharedLoadThenAttach(world, a_fault, stop, whole);
			stop.Rest();
			++a_orders;
			a_whole += whole;
			// The mirror: the property's name from the attach or a later update, and the newest capture of that material.
			for (const auto& update : world.names)
				if (update.number > world.attached)
					name = update.value;
			const MaterialCapture* newest = nullptr;
			for (const auto& capture : world.captures)
				if (capture.material == name && (!newest || capture.number > newest->number))
					newest = &capture;
			wrong += name != world.Named() || !newest || newest->value != world.Value(name);
		} while (std::ranges::next_permutation(schedule).found);
		return wrong;
	}

	void SharedOrders()
	{
		for (int written = 0; written < 2; ++written) {
			std::size_t orders = 0, whole = 0;
			Require(WrongSharedOrders(RepairFault::None, written, orders, whole) == 0, "an order of a material swap, a material write, a load and its attach loses one of them");
			Require(whole > 0 && whole < orders, "the orders must cover captures used whole and read again");
			std::printf("material swap and write of material %d: %zu orders, the capture used whole in %zu\n", written, orders, whole);
		}
		std::size_t orders = 0, whole = 0;
		Require(WrongSharedOrders(RepairFault::KeepsMaterial, 1, orders, whole) > 0, "the test does not find an attach that keeps the old material");
		Require(WrongSharedOrders(RepairFault::ReadBeforeNumber, 1, orders, whole) > 0, "the test does not find a record read again before the number");
	}

	void Verdicts()
	{
		Stamps stamps;
		// Never read through. Fixed, so that no two share a counter by chance.
		const auto object = [](std::uintptr_t a_index) { return reinterpret_cast<const void*>(0x10000 + a_index * 16); };
		const void *node = object(0), *skin = object(1), *swapped = object(2), *kept = object(3), *other = object(4), *alpha = object(5), *oldMaterial = object(6),
				   *material = object(7), *unviewed = object(8);
		using Keys = SceneRenderer::LoadedKeys<Stamps>;
		const auto key = [&](const void* a_key) { return Keys::Key{ a_key, stamps.Of(a_key) }; };
		const auto load = [&] {
			Keys keys;
			keys.structure = { key(node), key(skin) };
			keys.properties = { { key(swapped), 0 }, { key(kept), 0 }, { key(other), 1 } };
			keys.alphas = { key(alpha) };
			keys.materials = { key(oldMaterial), key(material), key(unviewed) };
			return keys;
		};
		const auto judge = [&](const Keys& a_keys, std::size_t a_changed = ~std::size_t{ 0 }) {
			return SceneRenderer::JudgeLoaded(stamps, a_keys, [=](std::size_t a_at) { return a_at == a_changed; });
		};
		using Indices = std::vector<std::uint32_t>;
		using Used = std::vector<std::uint8_t>;
		auto keys = load();
		auto verdict = judge(keys);
		Require(!verdict.refused && verdict.properties.empty() && verdict.alphas.empty() && verdict.materials == Used({ 1, 1, 0 }), "with no write a capture is used whole");
		// One property swapped its material. Another still names the old one, whose capture stays.
		stamps.Mark(swapped);
		verdict = judge(keys);
		Require(!verdict.refused && verdict.properties == Indices({ 0 }) && verdict.materials == Used({ 1, 1, 0 }), "only the property that moved is read again");
		// A material alone: its properties copy its fields, and its own capture is old.
		keys = load();
		stamps.Mark(oldMaterial);
		verdict = judge(keys);
		Require(verdict.properties == Indices({ 0, 1 }) && verdict.materials == Used({ 0, 1, 0 }), "a moved material's properties are read again and its capture is not used");
		keys = load();
		stamps.Mark(alpha);
		verdict = judge(keys);
		Require(!verdict.refused && verdict.alphas == Indices({ 0 }) && verdict.properties.empty(), "a moved alpha property is read again alone");
		keys = load();
		verdict = judge(keys, 1);
		Require(verdict.properties == Indices({ 2 }) && verdict.materials == Used({ 1, 0, 0 }), "a texture's view made since the load reads its material's properties again");
		keys.properties[1].unread = true;
		Require(judge(keys).properties == Indices({ 1 }), "a property whose material could not be read is read at the attach");
		for (const void* structure : { node, skin }) {
			keys = load();
			stamps.Mark(structure);
			Require(judge(keys).refused, "a moved node, geometry or skin refuses the capture");
		}
	}

	struct Entry
	{
		int id = 0;
	};

	void Table()
	{
		SceneRenderer::LoadedTable<Entry> table;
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

	// Loaders, attaches and releases by age at once: what comes out is what went in.
	void TableLoad()
	{
		constexpr int kThreads = 4, kRoots = 20'000;
		SceneRenderer::LoadedTable<Entry> table(kThreads * kRoots);
		static std::array<char, kThreads * kRoots> roots;
		std::atomic<std::size_t> out{ 0 };
		std::atomic<bool> loading{ true };
		std::vector<std::thread> threads;
		for (int t = 0; t < kThreads; ++t)
			threads.emplace_back([&, t] {
				for (int i = 0; i < kRoots; ++i)
					(void)table.Put(&roots[t * kRoots + i], std::make_unique<Entry>(), i, 1);
			});
		std::thread attach([&] {
			do
				for (const char& root : roots)
					out += table.Take(&root) ? 1 : 0;
			while (loading);
		});
		for (auto& thread : threads)
			thread.join();
		loading = false;
		attach.join();
		out += table.Expire(~0ull, 0, 0).size();
		Require(out == roots.size() && !table.Size() && !table.Bytes(), "every entry comes out once");
	}

	// An attach and the release by age at once: exactly one gets the entry.
	void TableRace()
	{
		constexpr int kRounds = 20'000;
		SceneRenderer::LoadedTable<Entry> table;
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
}

int main()
{
	Require(ConvertThreadToFiber(nullptr) != nullptr, "no fiber for the test");
	Orders();
	Threads();
	Sharing();
	SharedOrders();
	Verdicts();
	Table();
	TableLoad();
	TableRace();
}
