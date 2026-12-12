#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps a queued biped's 3D alive until the biped is destroyed.
 *
 * BipedAnim::root (+0x08, the skeleton root "NPC Root") is a raw pointer: the biped holds no reference to its actor's 3D. When an
 * actor lets go of its 3D (TESObjectREFR::Set3D with null), Character::SetBiped hands the old biped to the GarbageCollector's
 * biped queue (SE 35497 / AE 36464) and Set3D hands the 3D root, the fade node above the skeleton root, to its NiObject queue
 * (AddNiObject). The Garbage job pops the two queues independently, one entry of each per round in a rotating order, so the 3D
 * can be released first. The biped's destructor (BipedAnim::Dtor, SE 15491 / AE 15656) then removes its parts, and for a weapon
 * whose 3D still has a parent it reads two raw pointers into that 3D:
 * - the skeleton root, to look the weapon's bone up by name (NiAVObject::GetObjectByName);
 * - the 3D root, as the fade node of a skinned weapon's shader property (a bow's), whose children the decal removal walks
 *   (NiAVObject::RemoveDecals, AE 15723 -> 15208). The engine names the actor's 3D root there when it attaches a part.
 * In vanilla the 3D's release frees the whole skeleton and clears the weapon's parent, so both reads are skipped. A holder of
 * any skeleton node at or below the skeleton root (DCLF keeps scene nodes in its records and events) keeps the weapon's parent
 * alive, and the destructor follows the freed nodes.
 *
 * The fix takes a reference to both roots when a biped enters the queue and drops them after the biped's destructor, as if the
 * biped owned its 3D while it waits. Holding the skeleton root alone is not enough: it keeps the weapon's parent while the fade
 * node above it is freed. Holding the fade node alone would rely on nothing taking the skeleton off it meanwhile. The exit report
 * counts the destructors where the fix held the 3D root's last reference.
 */
struct BipedRootLifetimeFix : EngineFix
{
	std::string GetName() override { return "Biped Root Lifetime Fix"; }

	void Install() override;
};
