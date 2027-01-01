#include "ReferencesMapLockFix.h"

#include "Utils/VersionedRelocation.h"

namespace
{
	SRWLOCK mapLock = SRWLOCK_INIT;

	// This thread's exclusive holds. Nested ones go straight through.
	thread_local std::uint32_t exclusiveDepth = 0;
	// Set while this thread's cell take still holds the lock it took on entry.
	thread_local bool takeHolds = false;

	void LockExclusive()
	{
		if (exclusiveDepth++ == 0)
			AcquireSRWLockExclusive(&mapLock);
	}

	void UnlockExclusive()
	{
		if (--exclusiveDepth == 0)
			ReleaseSRWLockExclusive(&mapLock);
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
			AcquireSRWLockShared(&mapLock);
			const Arg result = func(a_1, a_2, a_3, a_4);
			ReleaseSRWLockShared(&mapLock);
			return result;
		}
		static inline REL::Relocation<Arg(Arg, Arg, Arg, Arg)> func;
	};

	/** @brief A map operation that runs whole under the exclusive lock, named by its tag. */
	template <class Tag>
	struct Change
	{
		static Arg thunk(Arg a_1, Arg a_2, Arg a_3, Arg a_4)
		{
			ExclusiveScope scope;
			return func(a_1, a_2, a_3, a_4);
		}
		static inline REL::Relocation<Arg(Arg, Arg, Arg, Arg)> func;
	};

	namespace Operation
	{
		struct EraseMoved;    // a moved reference's erase
		struct InsertMoved;   // a moved reference's insert; on AE the one in the unload handler
		struct InsertLoaded;  // AE: the insert in the load-game rebuild
		struct Clear;         // new game, load
		struct ClearAndFree;  // BGSSaveLoadGame's own clear
		struct FileExterior;  // file a reference under its exterior cell
		struct TakeExterior;  // take a reference out of its exterior cell's list
		struct FileInterior;  // file a reference under its interior cell
		struct TakeInterior;  // take a reference out of its interior cell's list
	}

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
	 * SE, the per-reference restore (35004).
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

	/** @brief A rel32 call, or 0. */
	std::uintptr_t FindFirstCall(std::uintptr_t a_function, std::size_t a_length, std::uintptr_t a_target)
	{
		for (std::uintptr_t at = a_function; at + 5 <= a_function + a_length; ++at) {
			if (Util::VersionedRelocation::IsCallTo(at, a_target))
				return at;
		}
		return 0;
	}
}

EngineFix::Result ReferencesMapLockFix::Install()
{
	using Util::VersionedRelocation::FindOnlyCall;

	const bool ae = REL::Module::IsAE();
	const auto take = REL::RelocationID(35003, 35909).address();
	// The cell take is about 0x1a0 bytes on SE and 0x350 on AE.
	const auto takeCallOut = FindFirstCall(take, REL::Relocate(0x1a0, 0x350), REL::RelocationID(35004, 35503).address());

	// SE's moved references insert is a function of its own (34710). AE inlines it as the hash map insert (18243) in the unload handler
	// (35570) and the load-game rebuild (35604).
	std::uintptr_t unloadInsert = 0;
	std::uintptr_t loadInsert = 0;
	if (ae) {
		const auto insert = REL::ID(18243).address();
		unloadInsert = FindOnlyCall(REL::ID(35570).address(), 0x320, insert);
		loadInsert = FindOnlyCall(REL::ID(35604).address(), 0x560, insert);
	}
	if (!takeCallOut || (ae && (!unloadInsert || !loadInsert)))
		return Refuse("unexpected code in the references map functions; another mod changed it");

	stl::detour_thunk<Lookup>(REL::RelocationID(34651, 35573));
	stl::detour_thunk<Change<Operation::EraseMoved>>(REL::RelocationID(34727, 35636));
	stl::detour_thunk<Change<Operation::ClearAndFree>>(REL::RelocationID(34999, 35905));
	stl::detour_thunk<Change<Operation::Clear>>(REL::RelocationID(35000, 35906));
	stl::detour_thunk<Change<Operation::FileExterior>>(REL::RelocationID(35001, 35907));
	stl::detour_thunk<Change<Operation::TakeExterior>>(REL::RelocationID(35002, 35908));
	stl::detour_thunk<Change<Operation::FileInterior>>(REL::RelocationID(34996, 35902));
	stl::detour_thunk<Change<Operation::TakeInterior>>(REL::RelocationID(34997, 35903));
	stl::detour_thunk<Take>(take);
	stl::write_thunk_call<TakeCallOut>(takeCallOut);
	if (ae) {
		stl::write_thunk_call<Change<Operation::InsertMoved>>(unloadInsert);
		stl::write_thunk_call<Change<Operation::InsertLoaded>>(loadInsert);
	} else {
		stl::detour_thunk<Change<Operation::InsertMoved>>(REL::ID(34710).address());
	}
	// The ones that went in still only take a lock, but an operation without it can change a map under a lookup.
	if (!Detoured<Lookup, Take, Change<Operation::EraseMoved>, Change<Operation::InsertMoved>, Change<Operation::Clear>, Change<Operation::ClearAndFree>,
			Change<Operation::FileExterior>, Change<Operation::TakeExterior>, Change<Operation::FileInterior>, Change<Operation::TakeInterior>>())
		return Refuse("some of the references map functions could not be hooked, so the lock does not cover them all");
	return Result::Applied;
}
