#pragma once

// The engine's threads as fibers: each may stop at any Step while others go on, in an order that comes from the seed.

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>

#include "Check.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <random>
#include <vector>

class Fibers
{
public:
	struct Thread
	{
		Fibers* owner = nullptr;
		void* fiber = nullptr;
		std::function<void()> runs;
		bool done = false;
	};

	Fibers(unsigned a_seed, int a_stopsOneIn) :
		random(a_seed), stopsOneIn(a_stopsOneIn) {}

	int Pick(int a_count) { return static_cast<int>(random() % static_cast<unsigned>(a_count)); }
	/** @brief Back to the scheduler, from inside a thread. */
	void Stop() { SwitchToFiber(scheduler); }
	/** @brief Others may go on meanwhile. */
	void Step()
	{
		if (current && (forced || Pick(stopsOneIn) == 0))
			Stop();
	}
	/** @brief The caller must be a fiber (ConvertThreadToFiber). */
	Thread& Start(std::function<void()> a_runs)
	{
		scheduler = GetCurrentFiber();
		auto& thread = *running.emplace_back(std::make_unique<Thread>(this, nullptr, std::move(a_runs)));
		thread.fiber = CreateFiber(64 * 1024, &Run, &thread);
		Require(thread.fiber, "no fiber");
		return thread;
	}
	bool Runs(const Thread& a_thread) const
	{
		return std::ranges::any_of(running, [&](const auto& a_one) { return a_one.get() == &a_thread; });
	}
	void Resume(Thread& a_thread)
	{
		current = &a_thread;
		SwitchToFiber(a_thread.fiber);
		current = nullptr;
		if (!a_thread.done)
			return;
		DeleteFiber(a_thread.fiber);
		std::erase_if(running, [&](const auto& a_one) { return a_one.get() == &a_thread; });
	}
	/** @brief Runs a_one a_count times, a few at once, in any order of their steps. */
	void Threads(int a_count, const std::function<void()>& a_one)
	{
		while (a_count || !running.empty()) {
			if (a_count && (running.empty() || (running.size() < 5 && Pick(4) == 0))) {
				(void)Start(a_one);
				--a_count;
			}
			Resume(*running[static_cast<std::size_t>(Pick(static_cast<int>(running.size())))]);
		}
	}

	std::vector<std::unique_ptr<Thread>> running;
	bool forced = false;  // the test says who goes on: every Step stops

private:
	static void __stdcall Run(void* a_thread)
	{
		auto& thread = *static_cast<Thread*>(a_thread);
		thread.runs();
		thread.done = true;
		thread.owner->Stop();
	}

	std::mt19937 random;
	const int stopsOneIn;
	Thread* current = nullptr;  // null: the test itself
	void* scheduler = nullptr;
};
