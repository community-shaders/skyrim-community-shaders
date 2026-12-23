#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <intrin.h>
#include <utility>

/**
* @brief What publishing costs, with CS_DCLF_PUBLISH_TIMES: the write hooks' own part apart from the scene lane's reads, the parts of a seal, and
* the waits for the writers' locks. publish-times.csv in the run folder has a row a seal, and the log the totals. In the processor's ticks until then,
* since a hook reads the clock several times and takes about a microsecond.
*/
namespace Simulation::Publication::Times
{
	namespace Detail
	{
		inline bool on = false;  // written once, before the writers' hooks are installed
	}
	inline bool On() { return Detail::on; }

	enum class Hook : std::uint8_t
	{
		ActorJob,
		Player3D,
		Republish,
		Foreign,
		GraphAnimation,
		WorldPass,
		Reference3D,
		Projectile,
		HavokJob,
		HavokOther,
		FeatureMove,
		GraphPlace,
		DynamicPass,
		CellNode,
		ForeignObject,
		Texcoords,
		kCount
	};
	inline constexpr std::size_t kHooks = static_cast<std::size_t>(Hook::kCount);

	enum class HookPart : std::uint8_t
	{
		Lane,  // the scene lane's reads
		Read,  // the writer's own reads, the index looked up for them
		Rest,  // its locks, its counters and the handing over
		kCount
	};
	inline constexpr std::size_t kHookParts = static_cast<std::size_t>(HookPart::kCount);

	enum class SealPart : std::uint8_t
	{
		Republish,        // the actors published again before the seal. In the hooks' time too
		Actors,           // the actors' table
		ObjectsTaken,     // the objects' records taken from the writers
		ObjectsCopied,    // the last table's records copied
		ObjectsMerged,    // the new records put over them
		ObjectsFinished,  // removals, the list of what changed and the table
		Scene,            // the scene family's
		kCount
	};
	inline constexpr std::size_t kSealParts = static_cast<std::size_t>(SealPart::kCount);

	enum class Lock : std::uint8_t
	{
		IndexShared,   // the writers' look-up
		IndexChanged,  // a key added or removed
		ActorsPending,
		ObjectsPending,
		kCount
	};
	inline constexpr std::size_t kLocks = static_cast<std::size_t>(Lock::kCount);

	namespace Detail
	{
		void Add(Hook a_hook, const std::array<std::uint64_t, kHookParts>& a_ticks);
		void Waited(Lock a_lock, std::uint64_t a_ticks);
		inline std::array<std::uint64_t, kSealParts> seal{};  // main thread
	}

	/** @brief One hook, from here to the end of its block. Hooks don't nest. */
	class HookTime
	{
	public:
		explicit HookTime(Hook a_hook) :
			hook(a_hook), last(On() ? __rdtsc() : 0) {}
		~HookTime()
		{
			if (!last)
				return;
			Enter(part);
			Detail::Add(hook, ticks);
		}
		HookTime(const HookTime&) = delete;
		HookTime& operator=(const HookTime&) = delete;

		/** @brief a_part begins, and the one before it ends. */
		void Enter(HookPart a_part)
		{
			if (!last)
				return;
			const auto now = __rdtsc();
			ticks[static_cast<std::size_t>(part)] += now - std::exchange(last, now);
			part = a_part;
		}

	private:
		const Hook hook;
		HookPart part = HookPart::Rest;
		std::uint64_t last;
		std::array<std::uint64_t, kHookParts> ticks{};
	};

	/** @brief Main thread, in a seal: a part of it, from here to the end of its block or to Enter. */
	class SealTime
	{
	public:
		explicit SealTime(SealPart a_part, bool a_seal = true) :
			part(a_part), last(a_seal && On() ? __rdtsc() : 0) {}
		~SealTime() { Enter(part); }
		SealTime(const SealTime&) = delete;
		SealTime& operator=(const SealTime&) = delete;

		void Enter(SealPart a_part)
		{
			if (!last)
				return;
			const auto now = __rdtsc();
			Detail::seal[static_cast<std::size_t>(part)] += now - std::exchange(last, now);
			part = a_part;
		}

	private:
		SealPart part;
		std::uint64_t last;
	};

	/** @brief a_take()'s guard, and the time until it was had. */
	template <class Take>
	auto Locked(Lock a_lock, Take&& a_take)
	{
		if (!On())
			return a_take();
		const auto start = __rdtsc();
		auto guard = a_take();
		Detail::Waited(a_lock, __rdtsc() - start);
		return guard;
	}

	/** @brief Main thread, at install: reads the switch. */
	void Install();
	/** @brief Main thread, at a seal's end: a row of the file. a_ns: the whole seal. */
	void Sealed(std::uint64_t a_ns);
}
