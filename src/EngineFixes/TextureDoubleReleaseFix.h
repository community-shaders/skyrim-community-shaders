#pragma once

#include "EngineFix.h"

/**
 * @brief Stops Skyrim 1.7 from releasing the D3D11 objects of an unloaded texture twice.
 *
 * 1.7 gave BSGraphics::Texture a destructor that releases the resource and its views, but kept the older
 * code that does the same right before it. The second release takes the reference counts below zero, so
 * D3D11 mostly never destroys the texture and video memory grows with every area visited. If it was
 * destroyed in between, the second release uses freed memory.
 */
struct TextureDoubleReleaseFix : EngineFix
{
	std::string GetName() override { return "Texture Double Release Fix"; }

	void Install() override;
};
