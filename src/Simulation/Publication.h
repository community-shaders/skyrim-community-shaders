#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>

/**
* @brief The simulation publication (docs/development/plans/snapsim-design.md, section 2.1).
*
* Engine writers publish what CS draws into CS-owned tables, one per writer family, and CS's readers read those tables instead of
* engine memory. Lane writers (job threads) fill the step being built; the step is sealed whole at the lane's sync point (in lockstep,
* every update), and readers take the newest sealed step, latest wins. Main-thread writers (the player's 3D update) publish into the
* step at once: the next Take carries them. Snapshot::Build stores Take()'s step in FrameSnapshot::sim, so DCLF's game half, the copy
* group's members and the render side read one pointer.
*
* CS_SIM_SNAPSHOT selects the mode: free (the default; readers read the publication) or observe (a diagnostic: readers read the engine and
* compare each read with the newest record, counting mismatches; with no lock left, those live reads race the lane's writers). Neither
* holds the engine's writers: the stages are released at the capture's end, no read window opens but the physics plugins' (U1), there is
* no update-end join and no guest stage-5 hold; the copy group's structure walks run at the lane's sync point
* (CopyGroup::SubmitStructure), and the scene family seeds its records at in-world attaches. Where the lane is not installed (an unchecked
* runtime, or Main::Update's sites patched by another plugin) no step is sealed: the mode is Off, readers read the engine, and the copy group's
* gate holds the engine's later writers instead (Snapshot/CopyGroup.h).
*
* A family's interface (for the leads of families B and C):
* - Define the family's table type with `static constexpr Family kFamily`. Tables are immutable once in a step; a reader holds the step.
* - Register a Hooks entry at install. Publication calls `take` on the main thread: at Seal with a_seal true (merge the lane writers'
*   records of the step and the main thread's), and at Take with a_seal false (merge only the main thread's records). It returns the
*   family's table for the step, the previous pointer when nothing changed. `beforeSeal` runs first at Seal, on the main thread, with
*   the lane step's jobs done (the join's republish).
* - Readers call `Step::Table<T>()`. Records hold values and CS keys (engine addresses used only as keys, never followed).
*/
namespace Simulation::Publication
{
	enum class Mode : std::uint8_t
	{
		Off,  // the lane is not installed: no publication
		Observe,
		Free
	};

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

	/** @brief CS_SIM_SNAPSHOT, read once; Off where the lane is not installed. Any thread. */
	Mode GetMode() noexcept;

	/** @brief The family's writers publish: observe or free. Any thread. */
	bool Publishes(Family a_family) noexcept;
	/** @brief The family's readers compare live reads with the records (observe). Any thread. */
	bool Observes(Family a_family) noexcept;
	/** @brief The family's readers read the records (free). Any thread. */
	bool Reads(Family a_family) noexcept;
	/** @brief The publication runs (free or observe): nothing holds the engine's writers for CS's reads. False only where the lane is not installed. Any thread. */
	bool Free() noexcept;

	const char* Name(Family a_family) noexcept;

	/** @brief A published step: each family's table. Immutable. */
	struct Step
	{
		std::uint64_t id = 0;       // lane steps sealed before it was made: the step whose writes it holds
		std::uint64_t version = 0;  // one more for every step made (seals and main-thread publishes)
		// The lane step whose writes it holds (Lane::SyncPoint, through Seal). Copied by Take.
		double time = 0.0;          // the lane's own time: the real seconds of every lane step sealed so far, each capped as the lane caps it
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

	/**
	* @brief Main thread, at the lane's sync point (every update in lockstep): the lane step's tables are sealed. a_game and a_real are the
	* step's game and real seconds (Lane::SyncPoint's).
	*/
	void Seal(float a_game, float a_real);

	/** @brief Main thread, at the frame snapshot's build: the newest sealed step with the main thread's records. Null when off. */
	std::shared_ptr<const Step> Take();

	/** @brief The step Take returned last. Any thread. Null when off. */
	std::shared_ptr<const Step> Newest();

	/** @brief Lane steps sealed so far. Main thread. */
	std::uint64_t SealedSteps() noexcept;

	/** @brief At plugin load, after Simulation::Lane::Install: reads the switches. */
	void Install();

	/** @brief The [SimPub] line. Any thread. */
	std::string StatsLine();
}
