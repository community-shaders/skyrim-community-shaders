#pragma once

#include "Snapshot/Ticks.h"

#include <cstdint>

/**
 * @brief The simulation step: what moves the NPCs, physics, scripts and the world, and when CS takes their results.
 *
 * One of two variants runs, chosen at the game's start: the engine's own order with one step in every unpaused Main::Update (UpdateStep.cpp), or the lane,
 * which steps at its own rate beside the main thread's updates (Simulation/Lane). Only the chosen one's hooks are written. Both end a step at SyncPoint,
 * and what CS reads of the simulation comes from the records sealed there (Publication.h).
 *
 * Plugins: once the game's data is loaded, CS sends the SKSE message kSimulationInterface (sender "CommunityShaders") with a SimulationInterface. A
 * callback added through it runs at every sync point, on the main thread. The steps are no messages of their own, since SKSE writes several lines to its
 * log for each one.
 */
namespace Simulation
{
	inline constexpr std::uint32_t kSimulationInterface = 0x43534C31;  // 'CSL1'

	/** @brief Valid during the callback only. */
	struct SimulationStep
	{
		std::uint64_t step = 0;  // steps so far, this one included
		float seconds = 0.0f;    // game seconds: the frame delta its jobs saw
		float realSeconds = 0.0f;
	};

	/** @brief The message's data. The function stays valid after the message. */
	struct SimulationInterface
	{
		using StepCallback = void (*)(const SimulationStep*);
		std::uint32_t version = 1;
		std::uint32_t decoupled = 0;                      // 1 when the lane runs at its own rate, 0 when every update steps
		void (*addStepCallback)(StepCallback) = nullptr;  // main thread, outside a step callback. A callback is never removed
	};

	enum class Variant : std::uint8_t
	{
		Lane,
		EngineUpdate
	};

	/** @brief The variant of the next start. Any thread. */
	Variant Setting() noexcept;
	void SetSetting(Variant a_variant) noexcept;

	/** @brief The setting at Install, or CS_SIM_LANE. Any thread after Install. */
	Variant Running() noexcept;

	/** @brief At plugin load, after the settings. A variant that can't install stops the game with a message that names the setting. */
	void Install();

	/** @brief Sends the plugins the SimulationInterface. Main thread. */
	void OnDataLoaded();

	/** @brief This update's game seconds. With the lane, the engine's global can hold the lane step's instead. Game thread: without the lane this reads that global. */
	float FrameSeconds() noexcept;

	/**
	 * @brief Whether the running Main::Update chose an unpaused pass, which it does before it processes the menus' messages: in the update that closes a
	 * pausing menu this is false though the UI no longer pauses. Main thread, up to the frame-job wait's return.
	 */
	bool InUnpausedPass() noexcept;

	/**
	 * @brief How many times the engine's TexcoordOffset buffer has flipped to a step's values. The controllers stamp their records with this count, and a
	 * reader takes the newest record stamped at or before the count it captured. Any thread.
	 */
	std::uint64_t TextureFlips() noexcept;

	/** @brief Steps at every sync point, the only place where NPCs' records change. Not for the player and the camera. Main thread. */
	Snapshot::LaneStep NpcGeneration() noexcept;

	/** @brief For the variants. Main thread. */
	namespace detail
	{
		/** @brief The main iteration's game seconds. */
		void SetFrameSeconds(float a_game) noexcept;
		void NoteTextureFlip() noexcept;
		/** @brief After a step's jobs, task pool and SKSE tasks: seals the step's records and runs the plugins' step callbacks. */
		void SyncPoint(float a_game, float a_real);
		/** @brief InUnpausedPass without the lane. */
		bool UpdateStepping() noexcept;
		void InstallUpdateStep();

		// BSTimer.delta and BSTimer.realTimeDelta.
		extern float* g_delta;
		extern float* g_realDelta;
	}
}
