// DecrementUnlessLast (Snapshot/SharedCount.h) beside other droppers: the worker never frees an object, and none is leaked or freed twice.
#include "Check.h"
#include "Snapshot/SharedCount.h"

#include <atomic>
#include <barrier>
#include <cstdio>
#include <thread>
#include <vector>

namespace
{
	struct Object
	{
		volatile long count = 0;
		std::atomic<int> freed{ 0 };
	};

	// What the engine's and the main thread's releases do: the one that reaches 0 frees.
	void Drop(Object& a_object)
	{
		if (_InterlockedDecrement(&a_object.count) == 0)
			a_object.freed.fetch_add(1);
	}

	// The worker before, between and after the two other droppers.
	void EachPlace()
	{
		for (int place = 0; place < 3; ++place) {
			Object object;
			object.count = 3;
			for (int other = 0; other < place; ++other)
				Drop(object);
			const bool dropped = Snapshot::DecrementUnlessLast(object.count);
			Require(dropped == (place < 2), "only the last reference is handed back");
			Require(!object.freed.load() && object.count == (dropped ? 2 - place : 1), "the worker takes one off, or nothing off the last one");
			for (int other = place; other < 2; ++other)
				Drop(object);
			if (!dropped)
				Drop(object);
			Require(object.freed.load() == 1 && object.count == 0, "an object was not freed exactly once, one thread after the other");
		}
	}
}

int main()
{
	EachPlace();
	constexpr std::size_t kObjects = 4096;
	constexpr int kRounds = 200;
	std::uint64_t handedBack = 0, droppedByWorker = 0;
	std::vector<Object> objects(kObjects);
	std::barrier start(3), end(3);
	std::atomic<bool> stop{ false };
	std::vector<Object*> last;
	const auto run = [&](auto&& a_each) {
		return std::thread([&, a_each] {
			for (;;) {
				start.arrive_and_wait();
				if (stop.load())
					return;
				for (auto& object : objects)
					a_each(object);
				end.arrive_and_wait();
			}
		});
	};
	std::thread engine = run([](Object& a_object) { Drop(a_object); });
	std::thread worker = run([&](Object& a_object) {
		if (!Snapshot::DecrementUnlessLast(a_object.count))
			last.push_back(&a_object);
	});
	for (int round = 0; round < kRounds; ++round) {
		for (auto& object : objects) {
			object.count = 3;  // the engine's, the main thread's and the worker's
			object.freed.store(0);
		}
		last.clear();
		start.arrive_and_wait();
		for (auto& object : objects)
			Drop(object);
		end.arrive_and_wait();
		// The next drain, on the main thread: what came back is the last reference.
		for (auto* object : last) {
			Require(!object->freed.load() && object->count == 1, "a reference handed back was not the last one");
			Drop(*object);
		}
		handedBack += last.size();
		droppedByWorker += kObjects - last.size();
		for (const auto& object : objects)
			Require(object.freed.load() == 1 && object.count == 0, "an object was not freed exactly once");
	}
	stop.store(true);
	start.arrive_and_wait();
	engine.join();
	worker.join();
	std::printf("SharedCountTests passed (%llu dropped by the worker, %llu handed back)\n", static_cast<unsigned long long>(droppedByWorker),
		static_cast<unsigned long long>(handedBack));
}
