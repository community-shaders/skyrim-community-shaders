// What the write hooks share without a lock: the numbers they hold open (NumberHolds.h), the listed objects (KeyCounts.h) and the scene's lights (SceneLights.h).
#include "Check.h"
#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/EngineAccess/Capture/KeyCounts.h"
#include "SceneRenderer/EngineAccess/Capture/NumberHolds.h"
#include "SceneRenderer/Gpu/SceneLights.h"
#include "Utils/WhileHeld.h"

#include "Fibers.h"

#include <array>
#include <set>
#include <string>
#include <thread>

namespace
{
	using namespace SceneRenderer;
	using namespace SceneRenderer::ScenePublish;

	// ---- NumberHolds ----

	void NumbersBelowTheFloorAreDone()
	{
		g_case = "holds";
		struct Tag;
		using Holds = NumberHolds<Tag>;
		constexpr int kThreads = 150, kRounds = 3, kEach = 200;  // more threads at once than one block has places
		static std::array<std::atomic<bool>, kThreads * kRounds * kEach * 2 + 1> done{};
		std::atomic<bool> stop{ false };
		std::uint64_t checked = 0;
		std::thread owner([&] {
			std::uint64_t before = 1;
			while (!stop.load()) {
				const auto floor = Holds::Floor();
				for (; before < floor; ++before, ++checked)
					Require(done[before].load(), "a number below the floor is in use");
			}
		});
		for (int round = 0; round < kRounds; ++round) {
			std::atomic<int> here{ 0 };
			std::vector<std::thread> threads;
			for (int t = 0; t < kThreads; ++t)
				threads.emplace_back([&] {
					for (int i = 0; i < kEach; ++i) {
						Holds::Open();
						if (!i)  // each has a place before any of them ends
							for (++here; here.load() < kThreads;)
								std::this_thread::yield();
						const auto one = Holds::Next();
						Holds::Open();
						const auto two = Holds::Next();
						Holds::Close();
						if (i % 8 == 0)
							std::this_thread::yield();
						done[two].store(true);
						done[one].store(true);
						Holds::Close();
					}
				});
			for (auto& thread : threads)
				thread.join();
		}
		stop = true;
		owner.join();
		Require(Holds::Floor() == done.size(), "a thread that ended holds a number");
		for (auto before = checked + 1; before < Holds::Floor(); ++before)
			Require(done[before].load(), "a number was never done");
	}

	/** @brief a_body(), and whether a structured exception came out of it. */
	template <class Body>
	__declspec(noinline) bool Faults(Body& a_body)
	{
		bool caught = false;
		__try {
			Util::Detail::CallBody(a_body);
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			caught = true;
		}
		return caught;
	}
	__declspec(noinline) int ReadNothing() { return *reinterpret_cast<const volatile int*>(std::uintptr_t{ 0x38 }); }

	void AnEndedThreadHoldsNothing()
	{
		g_case = "ended thread";
		struct Tag;
		using Holds = NumberHolds<Tag>;
		std::thread([] {
			Holds::Open();
			const auto number = Holds::Next();
			Require(Holds::Held() && Holds::Floor() <= number, "an open hold keeps the floor");
			const auto lowest = Holds::Lowest();
			Require(lowest.number && lowest.number <= number && lowest.thread == ::GetCurrentThreadId(), "the lowest hold names its thread");
		}).join();
		Require(Holds::Floor() == 2 && !Holds::Lowest().number, "a thread that ended with an open hold keeps the floor");
		std::thread([] {
			Require(!Holds::Held(), "a new thread has the ended one's hold");
			Holds::Open();
			(void)Holds::Next();
			Holds::Close();
		}).join();
		Require(Holds::Floor() == 3, "a later thread at the ended one's place keeps the floor");
	}

	void ACaughtExceptionClosesTheHold()
	{
		g_case = "caught exception";
		struct Tag;
		using Holds = NumberHolds<Tag>;
		struct Hold
		{
			Hold() { Holds::Open(); }
			~Hold() { Holds::Close(); }
		};
		int abandoned = 0;
		std::uint64_t number = 0;
		const auto held = [&](auto&& a_end) {
			Util::WhileHeld([] { return Hold(); },
				[&](const Hold&) {
					number = Holds::Next();
					Require(Holds::Floor() <= number, "the hold is not open in its body");
					a_end();
				},
				[&] { ++abandoned; });
		};
		const auto closed = [&](int a_abandoned) { return !Holds::Held() && Holds::Floor() > number && !Holds::Lowest().number && abandoned == a_abandoned; };

		held([] {});
		Require(closed(0), "a body that ends leaves its hold open");

		auto fault = [&] { held([] { (void)ReadNothing(); }); };
		Require(Faults(fault), "the fault was swallowed");
		Require(closed(1), "a caught fault leaves the hold open");

		auto nested = [&] { held([&] { held([] { (void)ReadNothing(); }); }); };
		Require(Faults(nested), "the nested fault was swallowed");
		Require(closed(3), "a caught fault leaves one of two holds open");

		bool thrown = false;
		try {
			held([] { throw 1; });
		} catch (int) {
			thrown = true;
		}
		Require(thrown && closed(4), "a C++ exception closes the hold once");

		int pushed = 0;
		auto change = [&] {
			ChangeOrder::PushNumbered<Hold>(&Holds::Next, [&] { number = Holds::Floor(); return ReadNothing(); }, [&](int, std::uint64_t) { ++pushed; }, [&] { ++abandoned; });
		};
		Require(Faults(change) && !pushed, "a change whose read faults is pushed");
		Require(closed(5), "a change whose read faults keeps its number");
	}

	// ---- KeyCounts ----

	struct Yields
	{
		static void At() noexcept
		{
			thread_local std::minstd_rand random(static_cast<unsigned>(std::hash<std::thread::id>{}(std::this_thread::get_id())));
			if (random() % 8 == 0)
				std::this_thread::yield();
		}
	};

	constexpr int kCounting = 8, kRounds = 400;

	/** @brief a_body(thread, counts, meet) on kCounting threads at once, while their owner folds. A meet returns once every thread is there. */
	void Count(const std::function<void(int, KeyCounts<Yields>&, const std::function<void()>&)>& a_body)
	{
		KeyCounts<Yields> counts;
		std::atomic<bool> stop{ false };
		std::atomic<int> arrived{ 0 };
		std::thread owner([&] {
			for (std::size_t most = 0; !stop.load(); most = (most + 1) % 7)
				counts.Fold(most);
		});
		std::vector<std::thread> threads;
		for (int t = 0; t < kCounting; ++t)
			threads.emplace_back([&, t] {
				int phase = 0;
				a_body(t, counts, [&] {
					++phase;
					arrived.fetch_add(1);
					while (arrived.load() < phase * kCounting)
						std::this_thread::yield();
				});
			});
		for (auto& thread : threads)
			thread.join();
		stop = true;
		owner.join();
	}

	void EachKeyHasOneFirstAndOneLast()
	{
		g_case = "counts";
		static int keys[kCounting + 1];
		std::atomic<int> firsts{ 0 }, lasts{ 0 };
		Count([&](int a_thread, auto& a_counts, const auto& a_meet) {
			const void* const own = &keys[a_thread];
			const void* const all = &keys[kCounting];
			for (int round = 0; round < kRounds; ++round) {
				Require(!a_counts.Remove(own), "one that isn't there went");
				Require(a_counts.Add(own) && a_counts.Has(own), "an own key's first");
				Require(!a_counts.Add(own), "an own key's second");
				Require(!a_counts.Remove(own) && a_counts.Has(own), "one of two went");
				firsts += a_counts.Add(all);
				a_meet();
				Require(firsts.load() == round + 1 && a_counts.Has(all), "a shared key has one first");
				a_meet();
				lasts += a_counts.Remove(all);
				a_meet();
				Require(lasts.load() == round + 1 && !a_counts.Has(all), "a shared key has one last");
				Require(a_counts.Remove(own) && !a_counts.Has(own), "an own key's last");
				a_meet();
			}
		});
	}

	void AKeyIsSetOnce()
	{
		g_case = "set keys";
		static int key;
		std::atomic<int> changes{ 0 };
		Count([&](int, auto& a_counts, const auto& a_meet) {
			for (int round = 0; round < 2 * kRounds; ++round) {
				const bool listed = round % 2 == 0;
				changes += a_counts.Set(&key, listed);
				a_meet();
				Require(changes.load() == round + 1 && a_counts.Has(&key) == listed, "threads that set one key change it once");
				a_meet();
			}
		});
	}

	// ---- SceneLights, against a small engine whose threads are fibers that stop between their steps ----

	// The mutations that the test has to notice. The steps are the plugin's (SceneLights.h), so what the world gives them does the wrong thing.
	enum class Wrong
	{
		None,
		ReadFirst,   // a read takes its order after it read
		FindFirst,   // a hook looks for the lights before the engine's write
		NotAgain,    // the owner doesn't read what is new in an index
		FloorLater,  // the floor is read after the logs were taken
		KeepsKeys    // an attach's hook reads no keys
	};

	struct Types
	{
		using Value = int;
		using Hold = std::shared_ptr<const void>;
		static Hold Adopt(const void* a_light)
		{
			return Hold(a_light, [](const void*) {});
		}
		static void KeepAbove(int&, int) {}
	};
	using Lights = SceneLights<Types>;

	struct World : Fibers
	{
		struct Object
		{
			Object* parent = nullptr;
			const void* own = nullptr;
			int place = 1;
		};
		struct Light
		{
			int id = 0;
			Object* node = nullptr;
			int colour = 1;
			bool queued = false, busy = false;
		};
		struct Record
		{
			int kind = 0;
			LightAdded added;
			LightRemoved removed;
			LightRead<int> read;
			std::vector<const void*> keys;
		};
		using Log = std::vector<Record>;

		World(unsigned a_seed, Wrong a_wrong) : Fibers(a_seed, 2), wrong(a_wrong)
		{
			for (int i = 0; i < 4; ++i) {
				lights[i].id = i;
				lights[i].node = &objects[8 + i];
				objects[8 + i].parent = &objects[Pick(6)];
			}
			for (int i = 0; i < 6; ++i)
				if (i % 2)
					objects[i].own = &references[i / 2];
		}

		const Wrong wrong;
		std::array<Object, 12> objects;  // the last four are the lights'
		std::array<Light, 4> lights;
		int references[3]{};
		Lights scene;
		std::vector<std::unique_ptr<Log>> logs;
		std::uint64_t number = 0;
		std::atomic<std::uint64_t> order{ 0 };
		LightLogs<int> taken;
		std::multiset<std::uint64_t> held;
		bool cutting = false;

		// ---- The hooks ----

		std::vector<const void*> KeysOf(const Object& a_node, const void*& a_cell, std::uint32_t& a_keys)
		{
			a_cell = nullptr;
			std::vector<const void*> keys{ &a_node };
			for (const auto* at = &a_node; at; at = at->parent)
				if (at->own) {
					keys.push_back(at->own);
					if (!a_cell)
						a_cell = at->own;
				}
			a_keys = static_cast<std::uint32_t>(keys.size());
			for (const auto* at = a_node.parent; at; at = at->parent)
				keys.push_back(at);
			return keys;
		}
		static int ValueOf(const Light& a_light)
		{
			int value = a_light.colour * 100;
			for (const auto* at = a_light.node; at; at = at->parent)
				value = value * 3 + at->place;
			return value;
		}
		Record Read(const Light& a_light, bool a_keyed)
		{
			Record record;
			record.kind = 2;
			const auto read = [&](LightRead<int>& a_read) {
				Step();
				a_read.value = ValueOf(a_light);
				if (a_keyed)
					record.keys = KeysOf(*a_light.node, a_read.cell, a_read.keys);
				Step();
			};
			if (wrong == Wrong::ReadFirst) {
				LightRead<int> early;
				read(early);
				record.read = ReadLightInOrder<int>(order, &a_light, a_keyed, [&](LightRead<int>& a_read) { a_read.value = early.value, a_read.cell = early.cell, a_read.keys = early.keys; });
			} else
				record.read = ReadLightInOrder<int>(order, &a_light, a_keyed, read);
			return record;
		}
		struct FoundLight
		{
			const Light* light = nullptr;
			bool keyed = false;
		};
		/** @brief The lights that the hook of a_key's move reads, or with a_attached the hook of its attach. */
		std::vector<FoundLight> Found(bool a_attached, const void* a_key)
		{
			std::vector<FoundLight> found;
			const auto index = scene.Read();
			const auto add = [&](const Lights::Light& a_light, bool a_keyed) { found.push_back({ static_cast<const Light*>(a_light.light), a_keyed && wrong != Wrong::KeepsKeys }); };
			if (index)
				a_attached ? index->Attached(a_key, add) : index->Moved(a_key, add);
			return found;
		}
		void Refresh(Log& a_log, const std::vector<FoundLight>& a_lights)
		{
			Step();
			for (const auto& [light, keyed] : a_lights) {
				a_log.push_back(Read(*light, keyed));
				Step();
			}
		}
		void One()
		{
			auto& log = *logs.emplace_back(std::make_unique<Log>());
			Step();
			switch (Pick(8)) {
			case 0:
			case 1:
				Cut(Pick(4) != 0);
				break;
			case 2:
			case 3:
				{  // an object moves, and its reference is named, or the objects above when there is none
					auto& light = lights[Pick(4)];
					auto* at = light.node;
					for (int up = Pick(4); up && at->parent; --up)
						at = at->parent;
					const auto look = [&] {
						// Which lights a write reaches is the engine's to say: those under the object.
						std::vector<FoundLight> found;
						std::set<const Light*> seen;
						for (const auto& one : lights)
							for (const auto* above = one.node; above; above = above->parent)
								if (above == at)
									for (const auto& held : Found(false, one.node))
										if (seen.insert(held.light).second)
											found.push_back(held);
						return found;
					};
					const auto early = wrong == Wrong::FindFirst ? look() : std::vector<FoundLight>{};
					Step();
					++at->place;
					Step();
					Refresh(log, wrong == Wrong::FindFirst ? early : look());
					break;
				}
			case 4:
				{
					auto& light = lights[Pick(4)];
					++light.colour;
					Step();
					Refresh(log, Found(false, light.node));
					break;
				}
			case 5:
			case 6:
				{  // an attach: one of the first six goes under one before it, or a light's node under another
					const int which = Pick(2) ? 1 + Pick(5) : 8 + Pick(4);
					auto& object = objects[which];
					object.parent = &objects[Pick(which < 6 ? which : 6)];
					Step();
					Refresh(log, Found(true, &object));
					break;
				}
			default:
				{
					auto& light = lights[Pick(4)];
					if (std::exchange(light.busy, true))
						break;
					if (light.queued) {
						light.queued = false;
						Step();
						const auto hold = held.insert(number + 1);
						Step();
						Record record;
						record.kind = 1;
						record.removed = { &light, ++number };
						Step();
						log.push_back(record);
						Step();
						held.erase(hold);
					} else {
						light.queued = true;
						Step();
						const auto hold = held.insert(number + 1);
						Step();
						Record record;
						record.added = { &light, light.node, ++number };
						Step();
						log.push_back(record);
						held.erase(hold);
						Step();
						log.push_back(Read(light, true));
					}
					light.busy = false;
				}
			}
		}

		// ---- The owner ----

		/** @brief a_seal: as the owner's at the end of a step. Else it only takes the logs. */
		void Cut(bool a_seal)
		{
			if (std::exchange(cutting, true))
				return;
			const auto floor = [&] { return held.empty() ? number + 1 : *held.begin(); };
			const auto take = [&](LightLogs<int>& a_out) {
				for (std::size_t i = 0; i < logs.size(); ++i) {
					auto& log = *logs[i];
					for (const auto& record : log) {
						if (record.kind == 0)
							a_out.Add(record.added, {});
						else if (record.kind == 1)
							a_out.Add(record.removed, {});
						else
							a_out.Add(record.read, std::as_bytes(std::span(record.keys)));
					}
					log.clear();
					Step();
				}
			};
			LightLogs<int> early;
			scene.TakeLogs(
				taken, a_seal,
				[&] {
					if (wrong == Wrong::FloorLater)
						take(early);
					const auto below = floor();
					Step();
					return below;
				},
				[&](LightLogs<int>& a_logs) {
					if (wrong == Wrong::FloorLater)
						a_logs = std::move(early);
					else
						take(a_logs);
				},
				[&](const LightLogs<int>&) { Step(); },
				[&](const void* a_light) {
					if (wrong == Wrong::NotAgain)
						return;
					const auto record = Read(*static_cast<const Light*>(a_light), true);
					scene.Take(record.read, record.keys);
				});
			cutting = false;
		}

		/** @brief What the owner has differs from the engine. */
		const char* Differs()
		{
			std::size_t queued = 0;
			const auto index = scene.Read();
			for (const auto& light : lights) {
				const auto* value = scene.Find(&light);
				if (!light.queued) {
					if (value)
						return "a light that left is there";
					continue;
				}
				++queued;
				if (!value)
					return "a light is missing";
				if (*value != ValueOf(light))
					return "a light has an old value";
				const void* cell = nullptr;
				std::uint32_t count = 0;
				const auto keys = KeysOf(*light.node, cell, count);
				for (std::size_t i = 0; i < keys.size(); ++i) {
					bool found = false;
					index->In(i < count ? index->keys : index->above, keys[i], [&](const Lights::Light& a_light) { found |= a_light.light == &light && a_light.cell == cell; });
					if (!found)
						return "a light isn't found by one of its keys";
				}
			}
			return scene.Size() == queued ? nullptr : "too many lights";
		}
	};

	const char* LightsOf(unsigned a_seed, Wrong a_wrong)
	{
		World world(a_seed, a_wrong);
		for (int round = 0; round < 6; ++round) {
			world.Threads(20, [&] { world.One(); });
			world.Cut(true);
			world.Cut(true);
			if (const char* what = world.Differs())
				return what;
		}
		return nullptr;
	}

	void LightsEndWithWhatTheEngineHolds()
	{
		ConvertThreadToFiber(nullptr);
		constexpr unsigned kSeeds = 6000;
		for (unsigned seed = 0; seed < kSeeds; ++seed) {
			g_case = "lights, seed " + std::to_string(seed);
			const char* what = LightsOf(seed, Wrong::None);
			Require(!what, what ? what : "");
		}
		for (const auto wrong : { Wrong::ReadFirst, Wrong::FindFirst, Wrong::NotAgain, Wrong::FloorLater, Wrong::KeepsKeys }) {
			g_case = "lights, mutation " + std::to_string(static_cast<int>(wrong));
			unsigned noticed = 0;
			for (unsigned seed = 0; seed < kSeeds && !noticed; ++seed)
				noticed += LightsOf(seed, wrong) != nullptr;
			Require(noticed, "a mutation isn't noticed");
		}
	}

	void ASweptLightLeaves()
	{
		g_case = "sweep";
		Lights scene;
		int light = 0, node = 0;
		scene.Take(LightAdded{ &light, &node, 1 });
		scene.Take(LightRead<int>{ &light, 1, 7, nullptr, 1, true }, std::array<const void*, 1>{ &node });
		scene.Publish(2);
		Require(scene.TakeChanged() && !scene.TakeChanged() && scene.Size() == 1, "the light is there");
		Require(scene.Sweep([](const Lights::Hold& a_hold) { return a_hold.use_count() > 2; }) == 0, "it stays");
		Require(scene.Sweep([](const Lights::Hold&) { return true; }) == 1 && !scene.Find(&light) && scene.TakeChanged(), "it leaves");
		scene.Publish(3);
		Require(scene.Read()->lights.empty(), "the index doesn't have it");
	}

	void ADetachedLightIsNoDifference()
	{
		g_case = "check of a detached light";
		Lights scene;
		int light = 0, cell = 0, other = 0;
		std::array<int, 3> nodes{};  // the light's own node, a reference, the node above, in the order the keys are sorted by
		const std::array<const void*, 3> attached{ &nodes[0], &nodes[1], &nodes[2] };
		scene.Take(LightAdded{ &light, &nodes[0], 1 });
		scene.Take(LightRead<int>{ &light, 5, 7, &cell, 2, true }, attached);
		const auto differs = [&](const void* a_cell, std::uint32_t a_keys, std::span<const void* const> a_places) {
			const LightRead<int> read{ &light, 6, 7, a_cell, a_keys, true };
			Require(!*scene.Unfound(read, a_places) == !scene.Differs(read, a_places), "a difference has a name");
			return scene.Differs(read, a_places);
		};
		Require(!differs(&cell, 2, attached), "nothing changed");
		Require(!differs(nullptr, 1, std::span(attached).first(1)), "a light that left the graph and still waits for its removal keeps what it had");
		Require(differs(&other, 2, attached) == 5, "another cell is a difference");
		Require(differs(&cell, 3, attached) == 5, "so is a key it can't be found by");
		Require(differs(&cell, 1, std::array<const void*, 2>{ &nodes[0], &nodes[1] }) == 5, "and an object above it that it doesn't know");
	}

	void ALightWrittenWithNoHookIsFollowed()
	{
		g_case = "doubted lights";
		Lights scene;
		int light = 0, other = 0, node = 0;
		int engine = 7;  // what the engine has for light
		std::uint64_t order = 0;
		std::size_t reads = 0;
		const auto read = [&](const void* a_light) {
			++reads;
			scene.Take(LightRead<int>{ a_light, ++order, a_light == &light ? engine : 1 }, {});
		};
		const auto seal = [&] {
			reads = 0;
			const auto count = scene.ReadDoubted(read);
			Require(count == reads, "each doubted light is read once");
			return reads;
		};
		scene.Take(LightAdded{ &light, &node, 1 });
		scene.Take(LightAdded{ &other, &node, 2 });
		read(&light), read(&other);
		Require(seal() == 0, "a light nobody doubts is not read");
		engine = 8;
		scene.Doubt(&light), scene.Doubt(&light);
		(void)scene.TakeChanged();
		Require(seal() == 1 && *scene.Find(&light) == 8 && scene.TakeChanged(), "a doubted light gets its value");
		for (engine = 9; engine < 12; ++engine)
			Require(seal() == 1 && *scene.Find(&light) == engine, "a light that goes on changing is followed");
		--engine;
		(void)scene.TakeChanged();
		Require(seal() == 1 && seal() == 0 && !scene.TakeChanged(), "one that stays the same is left");
		scene.Doubt(&light);
		scene.Take(LightRemoved{ &light, 3 });
		Require(seal() == 0 && !scene.Find(&light), "one that left is forgotten");
		scene.Doubt(&light);
		Require(seal() == 0, "a light that isn't here can't be doubted");
	}
}

int main()
{
	NumbersBelowTheFloorAreDone();
	AnEndedThreadHoldsNothing();
	ACaughtExceptionClosesTheHold();
	EachKeyHasOneFirstAndOneLast();
	AKeyIsSetOnce();
	ASweptLightLeaves();
	ADetachedLightIsNoDifference();
	ALightWrittenWithNoHookIsFollowed();
	LightsEndWithWhatTheEngineHolds();
}
