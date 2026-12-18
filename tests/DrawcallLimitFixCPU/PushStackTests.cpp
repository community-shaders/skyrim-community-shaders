// The order the scene pass relies on: an attach pushes its materials' captures, then its event. Whoever takes the event must find the
// captures, even while another thread is stopped in the middle of a push of its own.

#include "SceneRenderer/EngineAccess/Capture/PushStack.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <utility>
#include <vector>

namespace
{
	void Require(bool a_holds, const char* a_what)
	{
		if (a_holds)
			return;
		std::fprintf(stderr, "PushStackTests: %s\n", a_what);
		std::abort();
	}

	// A value whose owner can stop at any one of the moves a push makes, as a preempted thread would.
	struct Capture
	{
		static inline thread_local int t_stopAt = 0;  // counts the thread's moves down to the one that stops
		static inline std::atomic<bool> stopped{ false }, resume{ false };

		int number = 0;

		Capture() = default;
		explicit Capture(int a_number) : number(a_number) {}
		Capture(Capture&& a_other) noexcept { Take(a_other); }
		Capture& operator=(Capture&& a_other) noexcept
		{
			Take(a_other);
			return *this;
		}
		void Take(Capture& a_other)
		{
			if (t_stopAt && !--t_stopAt) {
				stopped = true;
				stopped.notify_one();
				resume.wait(false);
			}
			number = std::exchange(a_other.number, 0);
		}
	};
	using Captures = SceneRenderer::PushStack<Capture>;

	// Returns false once a push makes fewer moves than a_move.
	bool StoppedPush(int a_move)
	{
		Captures captures;
		SceneRenderer::PushStack<int> events;
		Capture::stopped = Capture::resume = false;
		std::atomic<bool> ended{ false };
		std::thread other([&] {
			Capture value(1);
			Capture::t_stopAt = a_move;
			captures.Push(std::move(value));
			ended = true;
			Capture::stopped = true;
			Capture::stopped.notify_one();
		});
		Capture::stopped.wait(false);
		const bool inside = !ended;

		captures.Push(Capture(2));
		events.Push(2);
		std::vector<int> found;
		const auto take = [&](Capture&& a_capture) { found.push_back(a_capture.number); };
		events.Drain([&](int a_number) {
			captures.Drain(take);
			Require(std::ranges::find(found, a_number) != found.end(), "an event was taken without the capture pushed before it");
		});

		Capture::resume = true;
		Capture::resume.notify_one();
		other.join();
		captures.Drain(take);
		Require(found.size() == 2, "a capture was lost or came twice");
		return inside;
	}

	void Threads()
	{
		constexpr int kThreads = 4, kEach = 50'000;
		SceneRenderer::PushStack<int> captures, events;
		std::atomic<int> running{ kThreads };
		std::vector<std::thread> threads;
		for (int t = 0; t < kThreads; ++t)
			threads.emplace_back([&, t] {
				for (int i = 0; i < kEach; ++i) {
					captures.Push(t * kEach + i);
					events.Push(t * kEach + i);
				}
				--running;
			});
		std::vector<std::uint8_t> seen(kThreads * kEach, 0);
		std::vector<int> last(kThreads, -1);
		std::vector<int> batch;
		std::size_t count = 0;
		const auto pass = [&] {
			batch.clear();
			events.Drain([&](int a_number) { batch.push_back(a_number); });
			captures.Drain([&](int a_number) {
				Require(!std::exchange(seen[a_number], std::uint8_t{ 1 }), "a capture came twice");
				Require(std::exchange(last[a_number / kEach], a_number) < a_number, "a thread's captures came out of their order");
			});
			for (const int number : batch)
				Require(seen[number], "an event was taken without the capture pushed before it");
			count += batch.size();
		};
		while (running)
			pass();
		for (auto& thread : threads)
			thread.join();
		pass();
		Require(count == seen.size(), "an event was lost");
	}
}

int main()
{
	int moves = 1;
	while (StoppedPush(moves))
		++moves;
	Require(moves > 1, "no push was stopped");
	Threads();
	std::printf("PushStackTests: stopped at each of %d moves of a push, then 4 threads: passed\n", moves - 1);
	return 0;
}
