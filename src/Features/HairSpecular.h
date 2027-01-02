#pragma once

#include "RenderGraph/GraphResources.h"
#include "Utils/ShaderDescriptor.h"

#include <memory>
#include <string_view>

struct HairSpecular : Feature
{
private:
	static constexpr std::string_view MOD_ID = "149011";

public:
	virtual inline std::string GetName() override { return "Hair Specular"; }
	virtual std::string GetDisplayName() override { return T("feature.hair_specular.name", "Hair Specular"); }
	virtual inline std::string GetShortName() override { return "HairSpecular"; }
	virtual inline std::string_view GetShaderDefineName() override { return "CS_HAIR"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.hair_specular.description", "Provides better hair shading with realistic specular highlights and tangent-based light interaction for more lifelike hair appearance."),
			{ T("feature.hair_specular.key_feature_1", "Realistic hair specular highlights"),
				T("feature.hair_specular.key_feature_2", "Enhanced hair glossiness and saturation controls"),
				T("feature.hair_specular.key_feature_3", "Separate specular and diffuse lighting multipliers"),
				T("feature.hair_specular.key_feature_4", "Tangent shift texture support for varied hair highlights") } };
	};

	/** @brief Returns true only for Lighting shader type. */
	virtual bool HasShaderDefine(RE::BSShader::Type shaderType) override { return shaderType == RE::BSShader::Type::Lighting; };

	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }

	/** @brief Loads the tangent shift DDS texture from disk, as a published graph texture. */
	virtual void SetupResources() override;

	/** @brief Installs the hook that reads the normal-flow marker from loaded NIFs. */
	virtual void PostPostLoad() override;

	/**
	 * @brief NIF marker for a hair normal-flow map: an NiIntegerExtraData with a nonzero value on the hair shape's
	 * BSLightingShaderProperty. Its normal map (slot 1) then holds the tangent-space normal xy in RG and the flow xy in BA.
	 */
	static constexpr const char* NormalFlowMarker = "CSHairNormalFlow";

	/**
	 * @brief Runtime flag a marked hair property carries. The engine reads Weapon_Blood only on weapons, so it means
	 * nothing on worn hair. Clones of the property (the player's hair, for one) copy it with the other flags.
	 */
	static constexpr auto NormalFlowFlag = Util::ShaderDescriptor::kHairNormalFlowFlag;

	/** @brief True for a hair-technique property marked as having a normal-flow map. */
	static bool HasNormalFlow(const RE::BSShaderProperty* a_property)
	{
		return a_property && Util::ShaderDescriptor::HasHairNormalFlow(a_property->flags.underlying());
	}

	struct Hooks
	{
		struct BSLightingShaderProperty_PostLinkObject
		{
			static void thunk(RE::BSLightingShaderProperty* a_property, RE::NiStream& a_stream);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_vfunc<0x1E, BSLightingShaderProperty_PostLinkObject>(RE::VTABLE_BSLightingShaderProperty[0]);
			logger::info("[HairSpecular] Installed hooks");
		}
	};

	struct alignas(16) Settings
	{
		uint Enabled = true;
		float HairGlossiness = 70.0f;
		float SpecularMult = 1.0f;
		float DiffuseMult = 1.0f;
		uint EnableTangentShift = true;
		float PrimaryTangentShift = 0.5f;
		float SecondaryTangentShift = -0.25f;
		float HairSaturation = 1.0f;
		float SpecularIndirectMult = 1.0f;
		float DiffuseIndirectMult = 1.0f;
		float BaseColorMult = 1.5f;
		float Transmission = 1.0f;
		uint EnableSelfShadow = true;
		float SelfShadowStrength = 1.0f;
		float SelfShadowExponent = 0.1f;
		float SelfShadowScale = 2.5f;
		uint HairMode = 1;  // 0: Kajiya-Kay, 1: Marschner
		uint pad[3];
	} settings;

	/** @brief The id SetupResources publishes the tangent shift texture under, which the scene renderer reads at t73. */
	static constexpr std::string_view kTangentShiftId = "HairSpecular::TangentShift";
	std::unique_ptr<GraphResources::Texture2D> graphTangentShift;

	/** @brief Draws the ImGui settings UI for hair shading model, specular, and self-shadow options. */
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
};