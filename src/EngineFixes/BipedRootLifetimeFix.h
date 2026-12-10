#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps a queued biped's skeleton root alive until the biped is destroyed.
 *
 * BipedAnim::root (+0x08) is a raw pointer: the biped holds no reference to its actor's 3D root. When an actor lets go of its 3D
 * (TESObjectREFR::Set3D with null), Character::SetBiped hands the old biped to the GarbageCollector's biped queue
 * (SE 35497 / AE 36464) and Set3D hands the root to its NiObject queue (AddNiObject). The Garbage job pops the two queues
 * independently, one entry of each per round in a rotating order, so the root can be released first. The biped's destructor
 * (BipedAnim::Dtor, SE 15491 / AE 15656) then removes its parts; for a weapon whose 3D still has a parent it looks the weapon's
 * bone up by name on the root (NiAVObject::GetObjectByName through the root's vtable), a virtual call through freed memory.
 * In vanilla the root's release frees the whole skeleton and clears the weapon's parent, so the lookup is skipped. A holder of
 * any skeleton node below the root (DCLF keeps scene nodes in its records and events) keeps the weapon's parent alive, and the
 * destructor follows the freed root.
 *
 * The fix takes a reference to the root when a biped enters the queue and drops it after the biped's destructor, as if the
 * biped owned its root while it waits. The exit report counts the destructors where that reference was the root's last.
 */
struct BipedRootLifetimeFix : EngineFix
{
	std::string GetName() override { return "Biped Root Lifetime Fix"; }

	void Install() override;
};
