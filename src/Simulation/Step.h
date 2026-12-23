#pragma once

#include "Snapshot/Ticks.h"

#include <cstdint>

/**
* @brief The simulation step: what moves the NPCs, physics, scripts and the world, and when CS takes their results.
*
* One of two variants runs, chosen at the game's start (the "Simulation Lane" setting):
* - EngineUpdate (UpdateStep.cpp): the engine's own order, one step in every unpaused Main::Update.
* - Lane (Simulation/Lane): the lane steps at its own rate beside the main thread's updates.
* Each needs its own hooks in Main::Update and the frame jobs, and only the chosen one's are written, so a change takes a restart.
* A variant that can't install stops the game with a message that names the setting.
*
* Both end a step at SyncPoint. What CS reads of the simulation comes from the records sealed there (Publication.h), so its readers
* do not know which variant runs. Questions only the lane can answer yes to (does a tail run, is this a main-only pass) are
* Simulation::Lane's, and its answer is no where it isn't installed.
*
* Plugins: at every sync point CS sends the SKSE message kSimulationStepPublished (sender "CommunityShaders") with a
* SimulationStepPublished, on the main thread, after the step's jobs, task pool and SKSE tasks ran.
*/
namespace Simulation
{
	/** @brief The SKSE message type of "simulation step published". */
	inline constexpr std::uint32_t kSimulationStepPublished = 0x43534C31;  // 'CSL1'

	/** @brief The message's data. Version 1. */
	struct SimulationStepPublished
	{
		std::uint32_t version = 1;
		std::uint32_t decoupled = 0;  // 1 when the lane runs at its own rate, 0 when every update steps
		std::uint64_t step = 0;       // steps so far, this one included
		float seconds = 0.0f;         // the step's game seconds (the frame delta its jobs saw)
		float realSeconds = 0.0f;     // the step's real seconds
	};

	enum class Variant : std::uint8_t
	{
		Lane,
		EngineUpdate
	};

	/** @brief The setting: the variant of the next start. Any thread. */
	Variant Setting() noexcept;
	void SetSetting(Variant a_variant) noexcept;

	/** @brief The variant this game runs: the setting at Install, or CS_SIM_LANE. Any thread after Install. */
	Variant Running() noexcept;

	/** @brief At plugin load, after Scheduling::EngineJobs::Install and the settings: chooses the variant and installs it. */
	void Install();

	/**
	* @brief The game seconds of this update's main iteration, for CS's readers of the frame delta. With the lane, the engine's global
	* can hold the lane step's. Any thread.
	*/
	float FrameSeconds() noexcept;

	/**
	* @brief The running Main::Update chose an unpaused pass: it ran the player and the camera in game mode. The engine chooses before
	* it processes the menus' messages, so in the update that closes a pausing menu this is false though the UI no longer pauses. Main
	* thread, up to the frame-job wait's return.
	*/
	bool InUnpausedPass() noexcept;

	/**
	* @brief How many times the engine's TexcoordOffset buffer has flipped to a step's values. The controllers that write a buffer run
	* between two flips and stamp their texcoord records with this count; a reader that captured the index with a count takes the
	* newest record stamped at or before it. Between two flips every material's TexcoordOffset reads the same. Any thread.
	*/
	std::uint64_t TextureFlips() noexcept;

	/**
	* @brief The NPC generation, for captures that keep what they made from NPCs' records: it steps at every sync point, and those
	* records change only there. The player and the camera are not covered: they change every update. Main thread.
	*/
	Snapshot::LaneStep NpcGeneration() noexcept;

	/** @brief For the variants. */
	namespace detail
	{
		/** @brief The main iteration's game seconds, where the engine's global can hold another step's. Main thread. */
		void SetFrameSeconds(float a_game) noexcept;
		/** @brief The TexcoordOffset buffer flipped to a step's values. Main thread. */
		void NoteTextureFlip() noexcept;
		/**
		* @brief The sync point, after a step's jobs, task pool and SKSE tasks: the queued structure jobs walk the scene, the step's records
		* are sealed and the message goes out. a_game and a_real are the step's game and real seconds. Main thread.
		*/
		void SyncPoint(float a_game, float a_real);
		/** @brief InUnpausedPass without the lane: this update started its frame jobs. Main thread. */
		bool UpdateStepping() noexcept;
		/** @brief Installs the variant without the lane. */
		void InstallUpdateStep();

		// The engine's frame deltas: BSTimer.delta (SE 523660 / AE 410199) and BSTimer.realTimeDelta (SE 523661 / AE 410200).
		extern float* g_delta;
		extern float* g_realDelta;
	}
}
