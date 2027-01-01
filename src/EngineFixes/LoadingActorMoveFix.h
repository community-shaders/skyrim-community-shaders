#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps an actor in its cell while the background loader is still building its 3D.
 *
 * The engine's moved-body callback (SE 19399 / AE 19826) takes a collision body's world position for that of the reference above it, and
 * moves the reference to the cell there. Attaching a weapon during Actor::Load3D can run it for the weapon's body, whose clone can start
 * with a position far from the actor: the engine hands the shared model itself to a placed object when nothing else uses it. If the
 * cell there is not loaded, MoveRefToNewSpace clears the actor's 3D, which cancels its queued load and waits for it to end. That runs
 * inside the load, so the loader waits for itself, and the main thread joins it when it unloads the cell.
 *
 * Load3D holds the reference it builds in the thread's static TLS. The fix skips the callback for an actor held there: its 3D is not in
 * the world yet, so no body of it can have moved it. Skipping only the cancel's wait would let the load go on with an actor whose 3D and
 * equipment were just taken down.
 */
struct LoadingActorMoveFix : EngineFix
{
	std::string GetName() override { return "Loading Actor Move Fix"; }

	Result Install() override;
};
