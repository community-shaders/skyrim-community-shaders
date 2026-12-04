#pragma once

// Precision (Precision.dll, 2.0.6) under the Havok split's async step (havokasync.md, precision.md). Two of its hooks would run beside the
// tail's Havok step or beside the main thread's player phase:
// - Its main update (its call in Main::Update, SE 35565 +0x748 / AE 36564 +0xC26) runs its pending hits (the game's hit code, ragdoll
//   impulses, constraint walks), adds and removes attack bodies under the world lock, and clears the hits its contact listener
//   queues during the step. This file holds the step proper off while it runs, and it waits for a running step first.
// - Its world work after the Ragdoll post physics job's hit jobs (its call in SE 38112 +0x104 / AE 39068 +0xFC) clones skeletons,
//   adds and removes ragdolls, converts constraints and touches the player's 3D and graph. This file moves that call, with the
//   game's hit jobs it wraps, to the join after the player's Ragdoll post physics: the order the lane pass had, on the main thread.
// Its pre-step hook (in the step's psi-step loop, SE 76018 +0x2A9 / AE 77851 +0x407) and contact listener run inside the step and
// need nothing. Without this file's hooks, async acts as queue while Precision is loaded.

namespace Compat::Precision
{
	/**
	 * @brief Main thread, at kDataLoaded (after every plugin's own hooks), from Simulation::Physics when async is asked for: wraps
	 * Precision's two calls. True when both are in, or Precision is not loaded. False, logged, when a call site is not Precision's
	 * call; then nothing is patched.
	 */
	bool InstallAsync();
}
