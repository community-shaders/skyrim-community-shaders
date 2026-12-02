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
* CS_SIM_SNAPSHOT selects the mode: off (nothing installed, readers read the engine), observe (writers publish, readers read
* the engine and compare each read with the newest record, counting mismatches), read (readers read the publication; the locks stay),
* free (the default; readers read the publication and the locks are off: the stages are released at the capture's end, no read window but
* the physics plugins', no update-end join, no guest stage-5 hold; the copy group's structure walks run at the lane's sync point,
* CopyGroup::SubmitStructure, and the scene family seeds its records at in-world attaches). CS_SIM_SNAPSHOT_FAMILIES=actors,objects,scene
* limits observe and read to some families.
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
		Off,
		Observe,
		Read,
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

	/** @brief CS_SIM_SNAPSHOT, read once. Any thread. */
	Mode GetMode() noexcept;

	/** @brief The family's writers publish: observe, read or free, and the family is in CS_SIM_SNAPSHOT_FAMILIES. Any thread. */
	bool Publishes(Family a_family) noexcept;
	/** @brief The family's readers compare live reads with the records (observe). Any thread. */
	bool Observes(Family a_family) noexcept;
	/** @brief The family's readers read the records (read or free). Any thread. */
	bool Reads(Family a_family) noexcept;
	/** @brief CS_SIM_SNAPSHOT=free: the copy group's stage hold, the read window, the update-end join and guest's stage-5 hold are off. Any thread. */
	bool Free() noexcept;

	const char* Name(Family a_family) noexcept;

	/** @brief A published step: each family's table. Immutable. */
	struct Step
	{
		std::uint64_t id = 0;       // lane steps sealed before it was made: the step whose writes it holds
		std::uint64_t version = 0;  // one more for every step made (seals and main-thread publishes)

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

	/** @brief Main thread, at the lane's sync point (every update in lockstep): the lane step's tables are sealed. */
	void Seal();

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
