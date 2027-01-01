#pragma once

#include "EngineFix.h"

/**
 * @brief Releases a renderer texture's D3D objects once on Skyrim 1.7 and the GOG build (1.6.1179).
 *
 * Their renderer-texture release (Address Library id 77322) releases the texture, its UAV and its view twice: once explicitly, then again in
 * the members' destructors. Every creator still takes one reference per object, as on 1.6.1170. CS's handles free themselves at the last
 * reference, so the second Release reads freed memory. The fix skips the explicit releases.
 */
struct TextureDoubleReleaseFix : EngineFix
{
	std::string GetName() override { return "Texture Double Release Fix"; }

	Result Install() override;
};
