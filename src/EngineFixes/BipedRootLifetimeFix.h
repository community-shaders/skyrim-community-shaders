#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps a queued biped's 3D alive until the biped is destroyed.
 *
 * BipedAnim::root (+0x08, "NPC Root") is a raw pointer. When an actor lets go of its 3D, Character::SetBiped hands the old biped to the
 * GarbageCollector's biped queue (SE 35497 / AE 36464) and TESObjectREFR::Set3D hands the 3D root, the fade node above the skeleton root, to
 * its NiObject queue. The Garbage job pops the queues independently, so the 3D can be released first. The biped's destructor (SE 15491 /
 * AE 15656) then removes its parts, and for a weapon whose 3D still has a parent it reads two raw pointers into that 3D:
 * - the skeleton root, to look the weapon's bone up by name;
 * - the 3D root, as the fade node of a skinned weapon's shader property (a bow's), whose children the decal removal walks
 *   (NiAVObject::RemoveDecals, AE 15723 -> 15208).
 * In vanilla the 3D's release frees the whole skeleton and clears the weapon's parent, so both reads are skipped. A holder of any
 * skeleton node (DCLF keeps scene nodes in its records and events) keeps the weapon's parent alive, and the destructor follows the
 * freed nodes.
 *
 * The fix takes a reference to both roots when a biped enters the queue and drops them after its parts are removed. The skeleton root
 * alone would keep the weapon's parent while the fade node above it is freed. The fade node alone would rely on nothing taking the
 * skeleton off it meanwhile.
 */
struct BipedRootLifetimeFix : EngineFix
{
	std::string GetName() override { return "Biped Root Lifetime Fix"; }

	Result Install() override;
};
