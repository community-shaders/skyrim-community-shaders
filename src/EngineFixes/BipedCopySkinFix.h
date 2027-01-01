#pragma once

#include "EngineFix.h"

/**
 * @brief Gives every copy of a worn addon the same skin.
 *
 * BipedAnim::UpdateParts3D attaches a copy of an addon's model for each biped slot it is in, all in the same place. The race's skin comes
 * from the slot: the body slot has the torso texture, the hands slot the hand texture, most others none. Unless the addon brings its own
 * skin texture, the copies differ, and one in a slot without a skin keeps the mesh's human texture. They are equal in depth, so the
 * draw order picks the one that shows, and that order can change whenever the 3D is made again.
 *
 * The fix passes the engine's setter of a skin shape's texture and tint (SE 15561 / AE 15739) the slot whose skin is right: the race's
 * body slot if the addon is in it, else the lowest slot with a skin.
 */
struct BipedCopySkinFix : EngineFix
{
	std::string GetName() override { return "Biped Copy Skin Fix"; }

	Result Install() override;
};
