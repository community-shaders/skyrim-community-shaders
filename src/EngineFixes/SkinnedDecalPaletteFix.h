#pragma once

#include "EngineFix.h"

/**
 * @brief Lets hits leave decals, such as blood, on skinned meshes.
 *
 * BSTempEffectGeometryDecal::Initialize poses the hit mesh with its skin instance's bone matrices to find the triangles the decal covers,
 * and makes no decal when there are none. The engine fills them only when it draws the skin, which it never does here: the scene renderer
 * draws it from palettes of its own. So they are filled before the decal is made.
 */
struct SkinnedDecalPaletteFix : EngineFix
{
	std::string GetName() override { return "Skinned Decal Palette Fix"; }

	Result Install() override;

private:
	struct BSTempEffectGeometryDecal_Initialize
	{
		static void thunk(RE::BSTempEffectGeometryDecal* a_this);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
