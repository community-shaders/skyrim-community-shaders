#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps an actor in its cell while the background loader is still building its 3D.
 *
 * The engine's moved-body callback (SE 19399 / AE 19826) takes the world position of a collision body for the position of the
 * reference above it, and moves that reference to the cell there. Attaching a weapon during Actor::Load3D can run it for the
 * weapon's body. A weapon is cloned from its shared model, and the engine hands that model itself, not a clone, to a placed
 * object when nothing else uses it, so the clone can start with a position far from the actor. If the cell there is not
 * loaded, MoveRefToNewSpace clears the actor's 3D, which cancels the actor's queued load. The cancel waits for the load to
 * end, but it runs inside that load: the loader waits for itself, and the main thread joins it when it unloads the cell.
 *
 * Load3D holds the reference it builds in the thread's static TLS for its whole length. The fix skips the callback for an
 * actor held there: its 3D is not in the world yet, so no body of it can have moved it. Skipping the cancel's wait instead
 * would let the load go on with an actor whose 3D and equipment were just taken down.
 */
struct LoadingActorMoveFix : EngineFix
{
	std::string GetName() override { return "Loading Actor Move Fix"; }

	void Install() override;
};
