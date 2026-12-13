// What the write hooks share without a lock: the numbers they hold open (NumberHolds.h), the listed objects (KeyCounts.h) and the scene's lights (SceneLights.h).

#include "Features/DrawcallLimitFix/Core/Engine/Capture/KeyCounts.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/NumberHolds.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneLights.h"

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <set>
#include <string>
#include <thread>

namespace
{
	using namespace DCLF;
	using namespace DCLF::ScenePublish;

	std::string g_case;

	void Require(bool a_holds, const char* a_what)
	{
		if (a_holds)
			return;
		std::fprintf(stderr, "HookStateTests: %s (%s)\n", a_what, g_case.c_str());
		std::fflush(stderr);
		std::abort();
	}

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

	void EachKeyHasOneFirstAndOneLast()
	{
		g_case = "counts";
		constexpr int kThreads = 8, kRounds = 400;
		KeyCounts<Yields> counts;
		static int keys[kThreads + 1];
		std::atomic<bool> stop{ false };
		std::atomic<int> firsts{ 0 }, lasts{ 0 }, arrived{ 0 };
		std::thread owner([&] {
			for (std::size_t most = 0; !stop.load(); most = (most + 1) % 7)
				counts.Fold(most);
		});
		const auto meet = [&](int a_phase) {
			arrived.fetch_add(1);
			while (arrived.load() < a_phase * kThreads)
				std::this_thread::yield();
		};
		std::vector<std::thread> threads;
		for (int t = 0; t < kThreads; ++t)
			threads.emplace_back([&, t] {
				const void* const own = &keys[t];
				const void* const all = &keys[kThreads];
				int phase = 0;
				for (int round = 0; round < kRounds; ++round) {
					Require(!counts.Remove(own), "one that isn't there went");
					Require(counts.Add(own) && counts.Has(own), "an own key's first");
					Require(!counts.Add(own), "an own key's second");
					Require(!counts.Remove(own) && counts.Has(own), "one of two went");
					firsts += counts.Add(all);
					meet(++phase);
					Require(firsts.load() == round + 1 && counts.Has(all), "a shared key has one first");
					meet(++phase);
					lasts += counts.Remove(all);
					meet(++phase);
					Require(lasts.load() == round + 1 && !counts.Has(all), "a shared key has one last");
					Require(counts.Remove(own) && !counts.Has(own), "an own key's last");
					meet(++phase);
				}
			});
		for (auto& thread : threads)
			thread.join();
		stop = true;
		owner.join();
	}

	// ---- SceneLights, against a small engine whose threads are fibers that stop between their steps ----

	// The mutations of the hooks that the test has to notice.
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
	};
	using Lights = SceneLights<Types>;

	struct World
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

		explicit World(unsigned a_seed, Wrong a_wrong) : random(a_seed), wrong(a_wrong)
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

		std::mt19937 random;
		const Wrong wrong;
		std::array<Object, 12> objects;  // the last four are the lights'
		std::array<Light, 4> lights;
		int references[3]{};
		Lights scene;
		std::vector<std::unique_ptr<Log>> logs;
		std::uint64_t number = 0, order = 0;
		std::multiset<std::uint64_t> held;
		bool cutting = false;

		int Pick(int a_below) { return static_cast<int>(random() % static_cast<unsigned>(a_below)); }

		struct Fiber
		{
			World* world = nullptr;
			void* fiber = nullptr;
			std::function<void()> runs;
			bool done = false;
		};
		std::vector<std::unique_ptr<Fiber>> running;
		void* scheduler = nullptr;
		bool inside = false;

		static void __stdcall Run(void* a_fiber)
		{
			auto& fiber = *static_cast<Fiber*>(a_fiber);
			fiber.runs();
			fiber.done = true;
			SwitchToFiber(fiber.world->scheduler);
		}
		void Step()
		{
			if (inside && Pick(2) == 0)
				SwitchToFiber(scheduler);
		}
		void Threads(int a_count)
		{
			scheduler = GetCurrentFiber();
			while (a_count || !running.empty()) {
				if (a_count && (running.empty() || (running.size() < 5 && Pick(4) == 0))) {
					auto& fiber = *running.emplace_back(std::make_unique<Fiber>());
					fiber.world = this;
					fiber.runs = [this] { One(); };
					fiber.fiber = CreateFiber(64 * 1024, &Run, &fiber);
					--a_count;
				}
				auto& fiber = *running[static_cast<std::size_t>(Pick(static_cast<int>(running.size())))];
				inside = true;
				SwitchToFiber(fiber.fiber);
				inside = false;
				if (fiber.done) {
					DeleteFiber(fiber.fiber);
					std::erase_if(running, [&](const auto& a_one) { return a_one.get() == &fiber; });
				}
			}
		}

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
			record.read.light = &a_light;
			record.read.keyed = a_keyed;
			if (wrong != Wrong::ReadFirst)
				record.read.order = ++order;
			Step();
			record.read.value = ValueOf(a_light);
			if (a_keyed)
				record.keys = KeysOf(*a_light.node, record.read.cell, record.read.keys);
			Step();
			if (wrong == Wrong::ReadFirst)
				record.read.order = ++order;
			return record;
		}
		std::vector<const Light*> Found(bool a_above, const void* a_key)
		{
			std::vector<const Light*> found;
			const auto index = scene.Read();
			if (index)
				index->In(a_above ? index->above : index->keys, a_key, [&](const Lights::Light& a_light) { found.push_back(static_cast<const Light*>(a_light.light)); });
			return found;
		}
		void Refresh(Log& a_log, const std::vector<const Light*>& a_lights, bool a_keyed)
		{
			Step();
			for (const auto* light : a_lights) {
				a_log.push_back(Read(*light, a_keyed));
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
				Cut();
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
						std::vector<const Light*> found;
						std::set<const Light*> seen;
						for (const auto& one : lights)
							for (const auto* above = one.node; above; above = above->parent)
								if (above == at)
									for (const auto* held : Found(false, one.node))
										if (seen.insert(held).second)
											found.push_back(held);
						return found;
					};
					const auto early = wrong == Wrong::FindFirst ? look() : std::vector<const Light*>{};
					Step();
					++at->place;
					Step();
					Refresh(log, wrong == Wrong::FindFirst ? early : look(), false);
					break;
				}
			case 4:
				{
					auto& light = lights[Pick(4)];
					++light.colour;
					Step();
					Refresh(log, Found(false, light.node), false);
					break;
				}
			case 5:
			case 6:
				{  // an attach: one of the first six goes under one before it, or a light's node under another
					const int which = Pick(2) ? 1 + Pick(5) : 8 + Pick(4);
					auto& object = objects[which];
					object.parent = &objects[Pick(which < 6 ? which : 6)];
					Step();
					// A light's own node is among its keys.
					Refresh(log, Found(which < 6, &object), wrong != Wrong::KeepsKeys);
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

		void Take(std::vector<Record>& a_records)
		{
			// Any order between logs, and each kind at once, as the owner does.
			for (int kind = 0; kind < 3; ++kind)
				for (const auto& record : a_records)
					if (record.kind == kind) {
						if (kind == 0)
							scene.Take(record.added);
						else if (kind == 1)
							scene.Take(record.removed);
						else
							scene.Take(record.read, record.keys);
					}
		}
		void Cut()
		{
			if (std::exchange(cutting, true))
				return;
			const auto floor = [&] { return held.empty() ? number + 1 : *held.begin(); };
			auto below = floor();
			Step();
			std::vector<Record> taken;
			for (std::size_t i = 0; i < logs.size(); ++i) {
				auto& log = *logs[i];
				taken.insert(taken.end(), log.begin(), log.end());
				log.clear();
				Step();
			}
			if (wrong == Wrong::FloorLater)
				below = floor();
			Take(taken);
			Step();
			scene.Publish(below, [&](const void* a_light, const void*) {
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
			world.Threads(20);
			world.Cut();
			world.Cut();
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
		scene.Publish(2, [](const void*, const void*) {});
		Require(scene.TakeChanged() && !scene.TakeChanged() && scene.Size() == 1, "the light is there");
		Require(scene.Sweep([](const Lights::Hold& a_hold) { return a_hold.use_count() > 2; }) == 0, "it stays");
		Require(scene.Sweep([](const Lights::Hold&) { return true; }) == 1 && !scene.Find(&light) && scene.TakeChanged(), "it leaves");
		scene.Publish(3, [](const void*, const void*) {});
		Require(scene.Read()->lights.empty(), "the index doesn't have it");
	}
}

int main()
{
	NumbersBelowTheFloorAreDone();
	EachKeyHasOneFirstAndOneLast();
	ASweptLightLeaves();
	LightsEndWithWhatTheEngineHolds();
	std::puts("HookStateTests: passed");
	return 0;
}
