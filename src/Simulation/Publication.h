#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>

/**
* @brief The simulation publication.
*
* Engine writers publish what CS draws into CS-owned tables, one per writer family, and those tables are the one source of CS's
* readers, with and without the simulation lane (Step.h). A step's writers (job threads) fill the step being built; it is sealed
* whole at the sync point, and readers take the newest sealed step, latest wins. Main-thread writers (the player's 3D update)
* publish into the step at once: the next Take carries them. Snapshot::Build stores Take()'s step in FrameSnapshot::sim, so DCLF's
* game half, the copy group's members and the render side read one pointer.
*
* Nothing holds the engine's writers for CS's reads: the stages are released at the capture's end, and the jobs that walk the scene's
* structure run at the sync point (CopyGroup::SubmitStructure).
*
* A family's interface:
* - Define the family's table type with `static constexpr Family kFamily`. Tables are immutable once in a step; a reader holds the step.
* - Register a Hooks entry at install. Publication calls `take` on the main thread: at Seal with a_seal true (merge the lane writers'
*   records of the step and the main thread's), and at Take with a_seal false (merge only the main thread's records). It returns the
*   family's table for the step, the previous pointer when nothing changed. `beforeSeal` runs first at Seal, on the main thread, with
*   the lane step's jobs done (the join's republish).
* - Readers call `Step::Table<T>()`. Records hold values and CS keys (engine addresses used only as keys, never followed).
*/
namespace Simulation::Publication
{
	enum class Family : std::uint8_t
	{
		Actors,
		Objects,
		Scene,
		kCount
	};
	inline constexpr std::size_t kFamilies = static_cast<std::size_t>(Family::kCount);

	/**
	* @brief Which rate a record's values step at, for presentation interpolation (Snapshot/PresentationClock.h). Main: the main-thread
	* passes (the player, the player's mount, the first-person skeleton). Lane: the simulation lane's steps (everything else).
	*/
	enum class Clock : std::uint8_t
	{
		Main,
		Lane
	};

	const char* Name(Family a_family) noexcept;

	/** @brief A published step: each family's table. Immutable. */
	struct Step
	{
		std::uint64_t id = 0;       // lane steps sealed before it was made: the step whose writes it holds
		std::uint64_t version = 0;  // one more for every step made (seals and main-thread publishes)
		// The step whose writes it holds (SyncPoint, through Seal). Copied by Take.
		double time = 0.0;          // the simulation's own time: the real seconds of every step sealed so far, each capped as its variant caps it
		float seconds = 0.0f;       // the step's game seconds (the frame delta its jobs saw)
		std::int64_t sealNs = 0;    // steady_clock (QPC) nanoseconds at the seal

		/** @brief a_T's table, or null when its family does not publish. */
		template <class T>
		const T* Table() const
		{
			return static_cast<const T*>(tables[static_cast<std::size_t>(T::kFamily)].get());
		}

		std::array<std::shared_ptr<const void>, kFamilies> tables{};
	};

	/** @brief A family's entry points. Main thread. */
	struct Hooks
	{
		/** @brief The family's table for the step (see the header comment). Required. */
		std::shared_ptr<const void> (*take)(bool a_seal, std::uint64_t a_step) = nullptr;
		/** @brief At Seal, first: the lane step's jobs are done. Optional. */
		void (*beforeSeal)() = nullptr;
		/** @brief The family's counters for the [SimPub] line. Optional. */
		std::string (*stats)() = nullptr;
	};

	/** @brief At install, before the first Take. */
	void RegisterFamily(Family a_family, const Hooks& a_hooks);

	/** @brief Main thread, at the sync point: the step's tables are sealed. a_game and a_real are its game and real seconds. */
	void Seal(float a_game, float a_real);

	/** @brief Main thread, at the frame snapshot's build: the newest sealed step with the main thread's records. */
	std::shared_ptr<const Step> Take();

	/** @brief The step Take returned last, null before the first. Any thread. */
	std::shared_ptr<const Step> Newest();

	/** @brief Lane steps sealed so far. Main thread. */
	std::uint64_t SealedSteps() noexcept;

	/**
	* @brief At install: a_callback runs on the main thread at the capture, before Take. HDT-SMP's bone writes are done there and, with
	* the lane, the tail's writers still wait, so it may read what HDT-SMP wrote. One slot.
	*/
	void SetBeforeCapture(void (*a_callback)());
	/** @brief Main thread, first at the capture: runs it. */
	void CaptureBegins();

	/** @brief At plugin load, after Simulation::Install. */
	void Install();

	/** @brief The [SimPub] line. Any thread. */
	std::string StatsLine();
}
