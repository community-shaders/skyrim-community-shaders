#pragma once

#include "EngineFix.h"

/**
 * @brief Stops Skyrim 1.7 and the GOG build (1.6.1179) releasing a render target's texture that Scaleform's image loader never took a reference to.
 *
 * BSScaleformImageLoader::AddTexture (Address Library id 84469) wraps an engine render target for a menu: the local map's "Local_map" image
 * is kLOCAL_MAP. It reads the texture from the renderer's field (id 77377, no AddRef), and GTextureD3D1x's InitTexture takes its own
 * reference. Those builds then call Release on the texture, which 1.6.1170 does not, so every map menu open takes one reference from the field's owner.
 * Native D3D11 and DXVK keep a texture alive while its views exist. A texture that frees itself at zero (CS's engine target handles) is
 * freed after a few opens, and the next open wraps freed memory. The fix removes that one Release.
 */
struct ScaleformTargetReleaseFix : EngineFix
{
	std::string GetName() override { return "Scaleform Target Release Fix"; }

	Result Install() override;
};
