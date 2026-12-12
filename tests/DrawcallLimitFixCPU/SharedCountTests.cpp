// DecrementUnlessLast (Snapshot/SharedCount.h) beside other droppers: the worker never frees an object, and none is leaked or freed twice.

#include "Snapshot/SharedCount.h"

#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace
{
	struct Object
	{
		volatile long count = 0;
		std::atomic<int> freed{ 0 };
		std::atomic<int> freedBy{ 0 };
	};

	enum Who
	{
		kEngine = 1,
		kMain = 2,
		kWorker = 3
	};

	// What the engine's and the main thread's releases do: the one that reaches 0 frees.
	void Drop(Object& a_object, Who a_who)
	{
		if (_InterlockedDecrement(&a_object.count) == 0) {
			a_object.freedBy.store(a_who);
			a_object.freed.fetch_add(1);
		}
	}

	void Require(bool a_holds, const char* a_what)
	{
		if (a_holds)
			return;
		std::fprintf(stderr, "SharedCountTests: %s\n", a_what);
		std::abort();
	}
}

int main()
{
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
	std::thread engine = run([](Object& a_object) { Drop(a_object, kEngine); });
	std::thread worker = run([&](Object& a_object) {
		if (!Snapshot::DecrementUnlessLast(a_object.count))
			last.push_back(&a_object);
	});
	for (int round = 0; round < kRounds; ++round) {
		for (std::size_t i = 0; i < kObjects; ++i) {
			objects[i].count = 3;  // the engine's, the main thread's and the worker's
			objects[i].freed.store(0);
			objects[i].freedBy.store(0);
		}
		last.clear();
		start.arrive_and_wait();
		for (auto& object : objects)
			Drop(object, kMain);
		end.arrive_and_wait();
		// The next drain, on the main thread: what came back is the last reference.
		for (auto* object : last) {
			Require(!object->freed.load() && object->count == 1, "a reference handed back was not the last one");
			Drop(*object, kMain);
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
	Require(handedBack && droppedByWorker, "the race never went both ways");
	std::printf("SharedCountTests passed (%llu dropped by the worker, %llu handed back)\n", static_cast<unsigned long long>(droppedByWorker),
		static_cast<unsigned long long>(handedBack));
	return 0;
}
