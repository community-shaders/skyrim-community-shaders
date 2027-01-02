#pragma once

// While TruePBR is loaded, its Lighting shader hooks replace SetupMaterial for PBR passes and change the passes themselves. DCLF does the
// first in a material contributor and the second in pass rules, which apply whether or not TruePBR is loaded.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <array>
#include <cstdint>

namespace RE
{
	class BSShaderMaterial;
}

namespace DCLF::Integrations::TruePBR
{
	// The landscape's displacement (t80-t85) and RMAOS (t86-t91) layers. In static storage, as the contributor needs.
	inline constexpr std::array<std::uint32_t, 12> kTextureRegisters{ 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91 };
	// The Lighting property record's bits. The material's glint is enabled, or its projected material's.
	inline constexpr std::uint16_t kGlints = 1u << 0;
	// The property is PBR, and its material is the object or the landscape class.
	inline constexpr std::uint16_t kPbrObject = 1u << 1;
	inline constexpr std::uint16_t kPbrLandscape = 1u << 2;

	/** @brief Whether a vtable belongs to this DLL, meaning one of CS's own material classes. */
	bool OwnClass(const void* a_vtable);
	std::uint32_t PBRMaterialBytes(const RE::BSShaderMaterial& a_material);
	void PBRTextureFields(const RE::BSShaderMaterial& a_material, std::uint16_t* a_out, std::uint32_t& a_count);
	void SampleFrame(Api::MaterialContributorFrame& a_frame);
	bool PBRTakesPass(const Api::MaterialContributorEvaluation& a_evaluation);
	/** @brief Hands a pass back to vanilla when its diffuse, normal or RMAOS is missing. */
	Api::MaterialOutcome EvaluatePBR(Api::MaterialContributorEvaluation& a_evaluation);

	void InstallMaterialObjects(Api::InstallContext& a_context);
	/** @brief Pure. The row of the hybrid material that a non-PBR mesh's projection takes its values from, or negative. */
	std::int64_t MaterialObjectOf(const Api::LightingJoinView& a_view);
}
