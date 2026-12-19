#pragma once

#include "Feature.h"

/**
 * @brief Optional compile-time Dual Quaternion Skinning addon for skinned character and creature meshes.
 *
 * When installed and enabled, injects DUAL_QUATERNION_SKINNING into Lighting, Effect, and Utility shader
 * permutations so colour, motion-vector, depth, shadow, and normal passes deform together while preserving
 * volume under joint twist and smoothly falling back to Linear Blend Skinning on non-rigid or antipodal cases.
 */
struct DualQuaternionSkinning : Feature
{
private:
	static constexpr std::string_view MOD_ID = "203619";

public:
	virtual inline std::string GetName() override { return "Dual Quaternion Skinning"; }
	virtual inline std::string GetDisplayName() override { return T("feature.dual_quaternion_skinning.name", "Dual Quaternion Skinning"); }
	virtual inline std::string GetShortName() override { return "DualQuaternionSkinning"; }
	virtual inline std::string_view GetShaderDefineName() override { return "DUAL_QUATERNION_SKINNING"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type t) override
	{
		return t == RE::BSShader::Type::Lighting ||
		       t == RE::BSShader::Type::Effect ||
		       t == RE::BSShader::Type::Utility;
	}
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual bool UsesMainSettings() const override { return false; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.dual_quaternion_skinning.description", "Volume-preserving dual quaternion vertex skinning for characters and creatures, reducing joint candy-wrapper collapse under large twists."),
			{ T("feature.dual_quaternion_skinning.key_feature_1", "Order- and sign-invariant Markley quaternion blending with axial screw-translation compensation."),
				T("feature.dual_quaternion_skinning.key_feature_2", "Continuous C1 confidence fallback to Linear Blend Skinning for non-rigid scaling, extreme shear, and 180-degree antipodal ties."),
				T("feature.dual_quaternion_skinning.key_feature_3", "Cofactor-based orthonormal TBN and normal reconstruction across Lighting, Effect, and Utility passes.") } };
	}

	virtual void DrawSettings() override;
};
