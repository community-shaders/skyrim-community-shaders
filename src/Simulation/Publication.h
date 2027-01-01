#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>

/**
 * @brief The simulation publication: what engine writers write and CS draws, in CS-owned tables, one per writer family.
 *
 * A step's writers (job threads) fill the step being built, which is sealed whole at the sync point. Main-thread writers (the player's 3D update) publish
 * into the step at once, and the next Take carries them. Each frame snapshot holds the step it was built with, so the game half and the render side read
 * one pointer.
 *
 * A family defines its table type with `static constexpr Family kFamily` and registers Hooks. Tables are immutable once in a step. Engine addresses in them
 * are only keys, never followed.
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
	 * @brief Which rate a record's values step at (Snapshot/PresentationClock.h): every update (the player, the player's mount, the first-person skeleton),
	 * or the simulation's steps (everything else).
	 */
	enum class Clock : std::uint8_t
	{
		Main,
		Lane
	};

	/** @brief Immutable once published. */
	struct Step
	{
		std::uint64_t id = 0;       // steps sealed before it was made
		std::uint64_t version = 0;  // one more for every step made (seals and main-thread publishes)
		// Of the newest seal.
		double time = 0.0;        // the real seconds of every step sealed so far
		float seconds = 0.0f;     // the step's game seconds
		std::int64_t sealNs = 0;  // steady_clock

		/** @brief Null when its family does not publish. */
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
		/**
		 * @brief Required. The step's table, or the previous pointer when nothing changed. With a_seal it merges the lane writers' and the main thread's
		 * records, without it only the main thread's.
		 */
		std::shared_ptr<const void> (*take)(bool a_seal, std::uint64_t a_step) = nullptr;
		/** @brief At Seal, first, when the step's jobs are done. */
		void (*beforeSeal)() = nullptr;
		std::string (*stats)() = nullptr;
	};

	/** @brief At install, before the first Take. */
	void RegisterFamily(Family a_family, const Hooks& a_hooks);

	/** @brief Main thread, at the sync point, with the step's game and real seconds. */
	void Seal(float a_game, float a_real);

	/** @brief Main thread, at the frame snapshot's build: the newest sealed step with the main thread's records. */
	std::shared_ptr<const Step> Take();

	/** @brief What Take returned last. Any thread. */
	std::shared_ptr<const Step> Newest();

	/** @brief The newest sealed step's id. What the lane's writers write belongs to the one after it. Any thread. */
	std::uint64_t SealedStep() noexcept;

	/**
	 * @brief At install: a_callback runs on the main thread at the capture, before Take. HDT-SMP's bone writes are done there and the lane tail's writers
	 * still wait. One slot.
	 */
	void SetBeforeCapture(void (*a_callback)());
	/** @brief Main thread, first at the capture. */
	void CaptureBegins();

	/** @brief At plugin load, after Simulation::Install. */
	void Install();
}
