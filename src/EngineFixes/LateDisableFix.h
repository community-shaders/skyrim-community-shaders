#pragma once

#include "EngineFix.h"

/**
 * @brief Drops a queued Disable whose actor the garbage collector has taken.
 *
 * Actor::Disable (SE 36278 / AE 37267) only queues a task; BSTaskPool_HandleTask disables the actor when the queue is next drained, in
 * the Post process job. Deleting is not queued: GarbageCollector::Add (SE 35492 / AE 36459) takes the actor out of its cell, frees its
 * handle and sets its form ID to 0 at once. The engine runs both before one drain by itself: Main's queued console work (SE 21434 /
 * AE 21919) queues the Disable of `disable` and then collects the actor of `markfordelete`, just before the drain. The task holds
 * a reference, so the actor is still there, but Disable gives an actor with a process a movement controller, which looks its owner up
 * by form ID, finds none and is dereferenced.
 *
 * The order can't be put right at the drain, since the actor is already out of the world. Without the Disable it is what a delete of an
 * enabled actor leaves, which the engine supports: the actor and its process are destroyed with the last reference to it.
 */
struct LateDisableFix : EngineFix
{
	std::string GetName() override { return "Late Disable Fix"; }
	void Install() override;
};
