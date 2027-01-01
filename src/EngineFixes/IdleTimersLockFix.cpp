#include "IdleTimersLockFix.h"

#include "Utils/VersionedRelocation.h"

namespace
{
	SRWLOCK timersLock = SRWLOCK_INIT;

	struct ExclusiveScope
	{
		ExclusiveScope() { AcquireSRWLockExclusive(&timersLock); }
		~ExclusiveScope() { ReleaseSRWLockExclusive(&timersLock); }
		ExclusiveScope(const ExclusiveScope&) = delete;
		ExclusiveScope& operator=(const ExclusiveScope&) = delete;
	};

	/** @brief Allocated by the engine. */
	struct Timer
	{
		RE::TESIdleForm* idle;  // 00
		float left;             // 08, seconds
	};
	static_assert(sizeof(Timer) == 0x10);

	/** @brief The engine's BSTSmallArray<Timer*, 1>. */
	struct Timers
	{
		static constexpr std::uint32_t kLocal = 0x80000000;

		std::uint32_t capacity;  // 00, with kLocal while the one entry is stored in place
		std::uint32_t pad04;
		union
		{
			Timer* local;
			Timer** heap;
		};  // 08
		std::uint32_t size;  // 10
		std::uint32_t pad14;

		Timer** Data() { return (capacity & kLocal) ? &local : heap; }
	};
	static_assert(sizeof(Timers) == 0x18 && offsetof(Timers, size) == 0x10);

	/** @brief The countdown (SE 19728 / AE 20122), from an actor's animation update. */
	struct CountDown
	{
		static void thunk(RE::TESObjectREFR* a_ref)
		{
			auto* const timers = reinterpret_cast<Timers*>(a_ref->loadedData);
			// Most references have none. One added right now has nothing to count down yet.
			if (!timers || std::atomic_ref(timers->size).load(std::memory_order_relaxed) == 0)
				return;
			ExclusiveScope scope;
			func(a_ref);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief SE's add (38049). */
	struct Add
	{
		static std::uint64_t thunk(Timers* a_timers, Timer** a_timer)
		{
			ExclusiveScope scope;
			return func(a_timers, a_timer);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// AE's add is inlined: it allocates the timer, grows the array by one through a call, and stores the pointer after it. The lock has to
	// cover the store too, so the hook on the grow call stores the timer itself.
	thread_local Timer* newTimer = nullptr;

	struct AllocateTimer
	{
		static void* thunk(std::size_t a_size)
		{
			auto* const timer = func(a_size);
			newTimer = static_cast<Timer*>(timer);
			return timer;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief AE: the whole add. For the engine's "nothing was added" the caller skips its own store. */
	struct Grow
	{
		static constexpr std::uint32_t kNotAdded = 0xFFFFFFFF;

		static std::uint32_t thunk(std::uint32_t* a_size, void* a_allocator, std::uint32_t a_capacity, std::uint32_t a_entrySize)
		{
			auto* const timers = reinterpret_cast<Timers*>(reinterpret_cast<std::byte*>(a_size) - offsetof(Timers, size));
			ExclusiveScope scope;
			if (const auto index = func(a_size, a_allocator, a_capacity, a_entrySize); index != kNotAdded)
				timers->Data()[index] = newTimer;
			return kNotAdded;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief The idle picker (SE 24067 / AE 24570), given a copy of the timers. One instantiation per call. */
	template <int N>
	struct Pick
	{
		static RE::TESIdleForm* thunk(RE::TESIdleForm* a_idle, void* a_conditions, Timers* a_timers)
		{
			if (!a_timers)
				return func(a_idle, a_conditions, a_timers);
			std::vector<Timer> copies;
			AcquireSRWLockShared(&timersLock);
			copies.reserve(a_timers->size);
			for (std::uint32_t i = 0; i < a_timers->size; ++i)
				copies.push_back(*a_timers->Data()[i]);
			ReleaseSRWLockShared(&timersLock);
			std::vector<Timer*> entries;
			entries.reserve(copies.size());
			for (auto& copy : copies)
				entries.push_back(&copy);
			Timers timers{};
			timers.capacity = timers.size = static_cast<std::uint32_t>(entries.size());
			timers.heap = entries.data();
			return func(a_idle, a_conditions, &timers);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

EngineFix::Result IdleTimersLockFix::Install()
{
	using Util::VersionedRelocation::FindOnlyCall;

	const bool ae = REL::Module::IsAE();
	const auto pick = REL::RelocationID(24067, 24570).address();
	// AE inlines SE's 24105 into its two callers. The timers' part of 39004 is in its first 0x140 bytes.
	const auto firstPick = FindOnlyCall(REL::RelocationID(24105, 24602).address(), 0x120, pick);
	std::uintptr_t secondPick = 0;
	std::uintptr_t allocate = 0;
	std::uintptr_t grow = 0;
	if (ae) {
		const auto play = REL::ID(39004).address();
		secondPick = FindOnlyCall(REL::ID(24603).address(), 0x120, pick);
		allocate = FindOnlyCall(play, 0x140, REL::ID(10854).address());
		grow = FindOnlyCall(play, 0x140, REL::ID(68163).address());
	}
	if (!firstPick || (ae && (!secondPick || !allocate || !grow || allocate > grow)))
		return Refuse("unexpected code in the idle functions; another mod changed it");

	stl::detour_thunk<CountDown>(REL::RelocationID(19728, 20122));
	if (!Detoured<CountDown>())
		return Refuse("the timers' countdown could not be hooked");
	stl::write_thunk_call<Pick<0>>(firstPick);
	if (ae) {
		stl::write_thunk_call<Pick<1>>(secondPick);
		stl::write_thunk_call<AllocateTimer>(allocate);
		stl::write_thunk_call<Grow>(grow);
	} else {
		stl::detour_thunk<Add>(REL::ID(38049).address());
		// The countdown and the picks keep their lock, which does no harm without the add's.
		if (!Detoured<Add>())
			return Refuse("the timers' add could not be hooked");
	}
	return Result::Applied;
}
