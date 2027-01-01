#pragma once

// Precision (2.0.6) under a Havok step in the lane's tail. Two of its hooks would run beside that step or beside the main thread's player
// phase:
// - Its main update (its call in Main::Update, SE 35565 +0x748 / AE 36564 +0xC26, 1.7.104 +0xC38) runs its pending hits, adds and
//   removes attack bodies under the world lock, and clears the hits its contact listener queues during the step. This file waits for a
//   running step and holds the step proper off meanwhile.
// - Its world work after the Ragdoll post physics job's hit jobs (its call in SE 38112 +0x104 / AE 39068 +0xFC) clones skeletons, adds
//   and removes ragdolls and touches the player's 3D. This file moves that call, with the game's hit jobs it wraps, to the join after
//   the player's Ragdoll post physics, on the main thread.
// Its pre-step hook (SE 76018 +0x2A9 / AE 77851 +0x407) and contact listener run inside the step and need nothing. Without this file's
// hooks, every lane step runs inside its pass while Precision is loaded.

namespace Compat::Precision
{
	/**
	 * @brief Main thread, at kDataLoaded (after every plugin's own hooks), from Simulation::Physics. False, logged, when a call site is
	 * not Precision's call; then nothing is patched.
	 */
	bool Install();
}
