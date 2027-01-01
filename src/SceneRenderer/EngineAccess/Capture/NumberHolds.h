#pragma once

// The numbers that threads may still use. No engine types: the CPU tests compile it.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

// As Windows.h declares it, which this header leaves to others.
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentThreadId();

namespace SceneRenderer
{
	/**
	* @brief Numbers count up for everybody. A thread that takes some and has something to do before others may rely on them holds them open. Floor is the number below
	* which nothing is held, now or later. No locks: each thread has a place of its own, in blocks that are only ever added to. A thread that ends gives up what it
	* holds and leaves its place to a later one.
	*/
	template <class Tag>
	class NumberHolds
	{
	public:
		/** @brief The calling thread holds every number it takes from now on, until Close. They nest. */
		static void Open() noexcept
		{
			auto& mine = Mine();
			if (mine.depth++)
				return;
			// Stored before the thread takes a number. All of it is sequentially consistent: a Floor that doesn't see the hold, or not even its block, read
			// the counter before any number that the hold is for.
			mine.held->store(next.load(std::memory_order_seq_cst) + 1, std::memory_order_seq_cst);
		}
		static void Close() noexcept
		{
			if (auto& mine = Mine(); !--mine.depth)
				mine.held->store(0, std::memory_order_seq_cst);
		}
		static std::uint64_t Next() noexcept { return next.fetch_add(1, std::memory_order_seq_cst) + 1; }
		static std::uint64_t Floor() noexcept
		{
			// Before the places: a hold that opens after its place was looked at takes its numbers above this.
			std::uint64_t floor = next.load(std::memory_order_seq_cst) + 1;
			for (const auto* block = blocks.load(std::memory_order_seq_cst); block; block = block->next)
				for (const auto& place : block->places)
					if (const auto held = place.held.load(std::memory_order_seq_cst))
						floor = (std::min)(floor, held);
			return floor;
		}
		/** @brief Whether the calling thread holds numbers. */
		static bool Held() noexcept { return Mine().depth != 0; }
		/** @brief The lowest held number, 0 for none, and the system's id of the thread that holds it. For reports: the thread may let go meanwhile. */
		struct LowestHold
		{
			std::uint64_t number = 0;
			std::uint32_t thread = 0;
		};
		static LowestHold Lowest() noexcept
		{
			LowestHold lowest;
			for (const auto* block = blocks.load(std::memory_order_acquire); block; block = block->next)
				for (const auto& place : block->places)
					if (const auto held = place.held.load(std::memory_order_acquire); held && (!lowest.number || held < lowest.number))
						lowest = { held, place.thread.load(std::memory_order_relaxed) };
			return lowest;
		}

	private:
		struct Place
		{
			std::atomic<std::uint64_t> held{ 0 };
			std::atomic<bool> used{ false };
			std::atomic<std::uint32_t> thread{ 0 };
		};
		struct Block
		{
			std::array<Place, 64> places;
			Block* next = nullptr;
		};
		struct Thread
		{
			Place* place = Claim();
			std::atomic<std::uint64_t>* held = &place->held;
			std::uint32_t depth = 0;
			Thread() { place->thread.store(::GetCurrentThreadId(), std::memory_order_relaxed); }
			~Thread()
			{
				// An ended thread pushes nothing more, so a hold it never closed keeps nobody waiting.
				place->held.store(0, std::memory_order_seq_cst);
				place->used.store(false, std::memory_order_release);
			}
		};
		static Place* Claim()
		{
			for (auto* block = blocks.load(std::memory_order_acquire); block; block = block->next)
				for (auto& place : block->places)
					if (!place.used.load(std::memory_order_relaxed) && !place.used.exchange(true, std::memory_order_acq_rel))
						return &place;
			// Never freed.
			auto* block = new Block();
			block->places[0].used.store(true, std::memory_order_relaxed);
			block->next = blocks.load(std::memory_order_relaxed);
			while (!blocks.compare_exchange_weak(block->next, block, std::memory_order_seq_cst, std::memory_order_relaxed)) {}
			return &block->places[0];
		}
		static Thread& Mine()
		{
			thread_local Thread thread;
			return thread;
		}
		static inline std::atomic<std::uint64_t> next{ 0 };
		static inline std::atomic<Block*> blocks{ nullptr };
	};
}
