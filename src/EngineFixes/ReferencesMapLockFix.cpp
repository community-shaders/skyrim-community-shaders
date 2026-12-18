#include "ReferencesMapLockFix.h"

#include "Utils/Switches.h"
#include "Utils/VersionedRelocation.h"

namespace
{
	SRWLOCK mapLock = SRWLOCK_INIT;

	// How many exclusive holds this thread has. Nested holds go straight through.
	thread_local std::uint32_t exclusiveDepth = 0;
	// Set while this thread's cell take still holds the lock it took on entry.
	thread_local bool takeHolds = false;

	std::atomic<std::uint64_t> sharedTaken = 0;
	std::atomic<std::uint64_t> exclusiveTaken = 0;
	std::atomic<std::uint64_t> sharedWaits = 0;
	std::atomic<std::uint64_t> exclusiveWaits = 0;
	std::atomic<std::int64_t> nextSummaryTicks = 0;
	std::atomic<std::uint64_t> lastSummaryTotal = 0;
	constexpr auto kSummaryInterval = std::chrono::seconds(30);

	void SummarizeNow()
	{
		const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
		auto due = nextSummaryTicks.load(std::memory_order_relaxed);
		if (now < due)
			return;
		const auto next = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(kSummaryInterval).count();
		if (!nextSummaryTicks.compare_exchange_strong(due, next, std::memory_order_relaxed))
			return;
		const auto total = sharedTaken.load(std::memory_order_relaxed) + exclusiveTaken.load(std::memory_order_relaxed);
		if (lastSummaryTotal.exchange(total, std::memory_order_relaxed) == total)
			return;
		logger::info("[Engine Fixes] References Map Lock: {} lookups ({} waited), {} changes ({} waited)", sharedTaken.load(std::memory_order_relaxed),
			sharedWaits.load(std::memory_order_relaxed), exclusiveTaken.load(std::memory_order_relaxed), exclusiveWaits.load(std::memory_order_relaxed));
	}

	void LockExclusive()
	{
		if (exclusiveDepth++ != 0)
			return;
		if (!TryAcquireSRWLockExclusive(&mapLock)) {
			exclusiveWaits.fetch_add(1, std::memory_order_relaxed);
			AcquireSRWLockExclusive(&mapLock);
		}
		exclusiveTaken.fetch_add(1, std::memory_order_relaxed);
	}

	void UnlockExclusive()
	{
		if (--exclusiveDepth == 0) {
			ReleaseSRWLockExclusive(&mapLock);
			SummarizeNow();
		}
	}

	struct ExclusiveScope
	{
		ExclusiveScope() { LockExclusive(); }
		~ExclusiveScope() { UnlockExclusive(); }
		ExclusiveScope(const ExclusiveScope&) = delete;
		ExclusiveScope& operator=(const ExclusiveScope&) = delete;
	};

	// The hooked functions take at most four register arguments and no floats, so every hook passes the four argument
	// registers and the return register through unchanged.
	using Arg = std::uint64_t;

	/** @brief The moved references lookup (SE 34651 / AE 35573), from the cell loader's REFR record read. */
	struct Lookup
	{
		static Arg thunk(Arg a_1, Arg a_2, Arg a_3, Arg a_4)
		{
			if (exclusiveDepth != 0)
				return func(a_1, a_2, a_3, a_4);
			if (!TryAcquireSRWLockShared(&mapLock)) {
				sharedWaits.fetch_add(1, std::memory_order_relaxed);
				AcquireSRWLockShared(&mapLock);
			}
			const Arg result = func(a_1, a_2, a_3, a_4);
			ReleaseSRWLockShared(&mapLock);
			if ((sharedTaken.fetch_add(1, std::memory_order_relaxed) & 255) == 0)
				SummarizeNow();
			return result;
		}
		static inline REL::Relocation<Arg(Arg, Arg, Arg, Arg)> func;
	};

	/** @brief A map operation that runs whole under the exclusive lock. One instantiation per hooked function. */
	template <int N>
	struct Change
	{
		static Arg thunk(Arg a_1, Arg a_2, Arg a_3, Arg a_4)
		{
			ExclusiveScope scope;
			return func(a_1, a_2, a_3, a_4);
		}
		static inline REL::Relocation<Arg(Arg, Arg, Arg, Arg)> func;
	};

	/** @brief The cell take (SE 35003 / AE 35909): exclusive until TakeCallOut lets go, or to its return. */
	struct Take
	{
		static Arg thunk(Arg a_1, Arg a_2, Arg a_3, Arg a_4)
		{
			const bool outer = takeHolds;
			LockExclusive();
			takeHolds = true;
			const Arg result = func(a_1, a_2, a_3, a_4);
			if (takeHolds)
				UnlockExclusive();
			takeHolds = outer;
			return result;
		}
		static inline REL::Relocation<Arg(Arg, Arg, Arg, Arg)> func;
	};

	/**
	 * @brief The cell take's first call out after the cell's list has left the map: the changes map lookup (AE 35503) or, on
	 * SE, the per-reference restore (35004). Everything after it creates and restores references, which must run unlocked.
	 */
	struct TakeCallOut
	{
		static Arg thunk(Arg a_1, Arg a_2, Arg a_3, Arg a_4)
		{
			if (takeHolds) {
				takeHolds = false;
				UnlockExclusive();
			}
			return func(a_1, a_2, a_3, a_4);
		}
		static inline REL::Relocation<Arg(Arg, Arg, Arg, Arg)> func;
	};

	/** @brief The one rel32 call to a_target in [a_function, a_function + a_length), or 0 if there is none or more than one. */
	std::uintptr_t FindOnlyCall(std::uintptr_t a_function, std::size_t a_length, std::uintptr_t a_target)
	{
		std::uintptr_t found = 0;
		for (std::uintptr_t at = a_function; at + 5 <= a_function + a_length; ++at) {
			if (Util::VersionedRelocation::IsCallTo(at, a_target)) {
				if (found)
					return 0;
				found = at;
			}
		}
		return found;
	}

	/** @brief The first rel32 call to a_target in [a_function, a_function + a_length), or 0. */
	std::uintptr_t FindFirstCall(std::uintptr_t a_function, std::size_t a_length, std::uintptr_t a_target)
	{
		for (std::uintptr_t at = a_function; at + 5 <= a_function + a_length; ++at) {
			if (Util::VersionedRelocation::IsCallTo(at, a_target))
				return at;
		}
		return 0;
	}
}

void ReferencesMapLockFix::Install()
{
	if (REL::Module::IsVR()) {
		logger::info("[Engine Fixes] {} not applied: no verified VR addresses", GetName());
		return;
	}
	if (Switches::Off("CS_REFERENCES_MAP_LOCK")) {
		logger::info("[Engine Fixes] {} off (CS_REFERENCES_MAP_LOCK=0)", GetName());
		return;
	}

	const bool ae = REL::Module::IsAE();
	const auto take = REL::RelocationID(35003, 35909).address();
	// The cell take is about 0x1a0 bytes on SE and 0x350 on AE; the changes map lookup comes after the list leaves the map.
	const auto takeCallOut = FindFirstCall(take, REL::Relocate(0x1a0, 0x350), REL::RelocationID(35004, 35503).address());

	// On SE the moved references insert is a function of its own (34710). AE inlines it as the hash map insert (18243) in
	// the unload handler (35570) and the load-game rebuild (35604).
	std::uintptr_t unloadInsert = 0;
	std::uintptr_t loadInsert = 0;
	if (ae) {
		const auto insert = REL::ID(18243).address();
		unloadInsert = FindOnlyCall(REL::ID(35570).address(), 0x320, insert);
		loadInsert = FindOnlyCall(REL::ID(35604).address(), 0x560, insert);
	}
	if (!takeCallOut || (ae && (!unloadInsert || !loadInsert))) {
		logger::warn("[Engine Fixes] {} not applied: unexpected code in the references map functions (another mod or an unverified runtime)", GetName());
		return;
	}

	stl::detour_thunk<Lookup>(REL::RelocationID(34651, 35573));
	stl::detour_thunk<Change<0>>(REL::RelocationID(34727, 35636));  // moved references erase
	stl::detour_thunk<Change<1>>(REL::RelocationID(35000, 35906));  // clear (new game, load)
	stl::detour_thunk<Change<2>>(REL::RelocationID(34999, 35905));  // clear and free (BGSSaveLoadGame's own clear)
	stl::detour_thunk<Change<3>>(REL::RelocationID(35001, 35907));  // file a reference under its exterior cell
	stl::detour_thunk<Change<4>>(REL::RelocationID(35002, 35908));  // take a reference out of its exterior cell's list
	stl::detour_thunk<Change<7>>(REL::RelocationID(34996, 35902));  // file a reference under its interior cell
	stl::detour_thunk<Change<8>>(REL::RelocationID(34997, 35903));  // take a reference out of its interior cell's list
	stl::detour_thunk<Take>(take);
	stl::write_thunk_call<TakeCallOut>(takeCallOut);
	if (ae) {
		stl::write_thunk_call<Change<5>>(unloadInsert);
		stl::write_thunk_call<Change<6>>(loadInsert);
	} else {
		stl::detour_thunk<Change<5>>(REL::ID(34710).address());
	}
	logger::info("[Engine Fixes] {}: the references maps' lookups and changes take a reader-writer lock", GetName());
}
