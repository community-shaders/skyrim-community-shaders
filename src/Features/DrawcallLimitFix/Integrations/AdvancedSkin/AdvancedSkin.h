#pragma once

// What Advanced Skin gives DCLF's draws in place of its per-draw buffer (PS b7) and textures. The actor's wetness is a shading field,
// captured once per frame and copied to the actor's meshes. The material (b7's flags and profile, t71, t74, t72 and s15) is a table row
// that each skin surface's shading row names.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <array>
#include <cstdint>
#include <memory>

struct ID3D11ShaderResourceView;

namespace DCLF::Integrations::AdvancedSkin
{
	inline constexpr std::uint32_t kSkinPerGeometryRegister = 7;
	// In the order of a row's descriptors.
	inline constexpr std::array<std::uint32_t, 3> kMaterialTextureRegisters{ 71, 74, 72 };

	/** @brief One material table row, Skin.hlsli's DCLFSkinMaterialRow. */
	struct MaterialRow
	{
		float materialFlags[4];        // b7's: t71 bound, t74 bound, t72 is a BC5 normal-only map, thickness
		float profile[28];             // b7's Skin::SkinData
		std::uint32_t descriptors[4];  // t71, t74, t72 views and the s15 sampler, each heap index + 1, 0 for none
		float wetnessOverride[4];      // x: the editor's preview sweat, w: 1 when it replaces the actor's wetness
	};
	static_assert(sizeof(MaterialRow) == 160);

	/** @brief Render thread. The heap index of the sampler Skin's detail normal is read with (s15). a_owner gets what keeps it. */
	std::uint32_t DetailSamplerIndex(std::shared_ptr<const void>& a_owner);

	void InstallMaterials(Api::InstallContext& a_context);
}
