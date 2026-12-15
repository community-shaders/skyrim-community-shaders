#pragma once

#include "EngineFix.h"

/**
 * @brief Clears a lighting technique flag when the mesh's material does not hold what that technique reads.
 *
 * A mesh file names its shader type, which picks the material class, and its shader flags, which pick the technique to draw
 * with. The engine never compares them. When a file sets Glow_Map on a Default type, BSLightingShader::SetupMaterial reads
 * the glow texture past the material's end and uses whatever the heap holds there as a texture pointer.
 *
 * The flags are corrected when the mesh is loaded, so clones and everything that reads the property later get flags that fit.
 * Materials the game builds after loading (faces, skin tints, decals, landscape) get their flags set along with them.
 */
struct ShaderTypeFlagFix : EngineFix
{
	/** @brief Returns the human-readable name of this fix. */
	std::string GetName() override { return "Shader Type Flag Fix"; }

	/** @brief Hooks the lighting property's link step, after which its material is final. */
	void Install() override;

private:
	struct BSLightingShaderProperty_LinkObject
	{
		static void thunk(RE::BSLightingShaderProperty* a_property, RE::NiStream& a_stream);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
