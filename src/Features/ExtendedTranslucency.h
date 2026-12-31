#pragma once

#include "../Buffer.h"
#include "../Feature.h"

struct ExtendedTranslucency final : Feature
{
	virtual inline std::string GetName() override { return "Extended Translucency"; }
	virtual std::string GetDisplayName() override { return T("feature.extended_translucency.name", "Extended Translucency"); }
	virtual inline std::string GetShortName() override { return "ExtendedTranslucency"; }
	virtual inline std::string_view GetShaderDefineName() override { return "EXTENDED_TRANSLUCENCY"sv; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kTransparency; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.extended_translucency.description", "Extended Translucency provides realistic rendering of thin fabric and other translucent materials.\nThis feature supports multiple material models for different types of translucent surfaces."),
			{ T("feature.extended_translucency.key_feature_1", "Multiple translucency material models (rim edge, isotropic/anisotropic fabric)"),
				T("feature.extended_translucency.key_feature_2", "Realistic fabric translucency with directional light transmission"),
				T("feature.extended_translucency.key_feature_3", "Per-mesh overrides and shared presets (in-game scene browser, saved as JSON) or NIF extra data"),
				T("feature.extended_translucency.key_feature_4", "Configurable transparency and softness controls"),
				T("feature.extended_translucency.key_feature_5", "Performance-optimized translucency calculations") } };
	}
	/** @brief Returns true only for Lighting shader type. */
	virtual bool HasShaderDefine(RE::BSShader::Type shaderType) override { return RE::BSShader::Type::Lighting == shaderType; };
	/** @brief Installs the BSLightingShader geometry setup hooks after all plugins have loaded. */
	virtual void PostPostLoad() override;
	/** @brief Clears per-frame VS SRV binding tracking and evicts oversized stretch cache. */
	virtual void Reset() override;
	/** @brief Releases cached per-mesh vertex stretch GPU buffers. */
	virtual void ClearShaderCache() override;
	/** @brief Binds the current draw's per-vertex stretch SRV to VS slot t121 when needed. */
	void SetShaderResources(ID3D11DeviceContext* a_context);
	/** @brief Draws the ImGui settings UI for translucency material model and blend options. */
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/**
	 * @brief Sets the ExtraFeatureDescriptor for translucency on the current render pass.
	 *
	 * Reads per-geometry NiExtraData to determine the material model, falling back
	 * to the global default when no override is present.
	 * @param pass The BSRenderPass being set up for rendering.
	 */
	static void BSLightingShader_SetupGeometry(RE::BSRenderPass* pass);

	struct Hooks;

	enum MaterialModel : uint32_t
	{
		Disabled = 0,                          // In user settings, 0 means 'Disabled'
		RimLight = 1,                          // Legacy naive rim edge (no physical model)
		IsotropicFabric = 2,                   // Legacy 1D alpha / |v.n| model
		AnisotropicFabric = 3,                 // Legacy 2D fabric model (kept unchanged for compatibility/comparison)
		AnisotropicFabricRefined = 4,          // Refined exact 2D elliptical multi-ply fabric (no stretch)
		AnisotropicFabricUVStretch = 5,        // Refined 2D fabric + UV-to-world static stretch + pose stretch ("UV + Pose")
		AnisotropicFabricDynamicStretch = 6,   // Refined 2D fabric + pose (skinning) stretch only ("Pose Only")
		IsotropicFiberWeb = 7,                 // Refined isotropic planar fiber web (Ramanujan E(sin theta)/mu, no stretch)
		IsotropicFiberWebUVStretch = 8,        // Refined isotropic fiber web + UV-to-world areal stretch + pose stretch
		BeerLambertSlab = 9,                   // Homogeneous absorbing/scattering Beer-Lambert slab
		DielectricGlass = 10,                  // Thin glass/acrylic pane (Snell refraction + double-interface Schlick Fresnel)
		IsotropicFiberWebDynamicStretch = 11,  // Refined isotropic fiber web + pose (skinning) stretch only
		AnisotropicFabricUVOnly = 12,          // Refined 2D fabric + static UV-to-world stretch only (no pose stretch)
		IsotropicFiberWebUVOnly = 13,          // Refined isotropic fiber web + static UV-to-world stretch only (no pose stretch)
		Count = 14,

		DescriptorUseDefault = 0,  // In ExtraFeatureDescriptor, 0 means 'UseDefault' instead of 'Disabled' (unused by the shader)
		DescriptorDisabled = 31,   // In ExtraFeatureDescriptor, value >= Count means 'Disabled'
	};

	static constexpr uint32_t ExtraFeatureDescriptorShift = 16;
	static constexpr uint32_t ExtraFeatureDescriptorMask = 0x1F;
	static constexpr uint32_t VertexStretchSlot = 121;

	/// Menu-level decomposition of a MaterialModel: base model, formulation and stretch option.
	enum class BaseModel : int
	{
		Disabled,
		RimLight,
		Isotropic,
		Anisotropic,
		BeerLambertSlab,
		DielectricGlass,
		Count
	};
	enum class Formulation : int
	{
		Legacy,
		Refined
	};
	enum class StretchOption : int
	{
		None,
		UVOnly,
		PoseOnly,
		UVAndPose
	};
	struct ModelChoice
	{
		BaseModel base = BaseModel::Disabled;
		Formulation formulation = Formulation::Refined;
		StretchOption stretch = StretchOption::None;
	};
	static ModelChoice DecomposeModel(uint32_t a_model);
	static uint32_t ComposeModel(const ModelChoice& a_choice);

	/// Material parameters that define one translucency look. Shared by the global default, presets and per-mesh overrides.
	struct MaterialParams
	{
		uint32_t AlphaMode = MaterialModel::AnisotropicFabricRefined;
		float AlphaReduction = 0.f;
		float AlphaIncrease = 0.f;
		float AlphaSoftness = 0.f;
		float AlphaStrength = 0.f;
		float ThreadThickness = 1.0f;
		float StretchStrength = 1.0f;
		uint32_t UseNormalMap = 0;
		float GlassIOR = 1.5f;
		float WetnessStrength = 1.0f;
		float FiberIOR = 1.54f;
		float WetnessSwelling = 0.20f;

		bool operator==(const MaterialParams&) const = default;
	};

	/// Clamps every field to its valid range, falling back to a_defaults for non-finite values.
	static void SanitizeParams(MaterialParams& a_params, const MaterialParams& a_defaults);

	// Global default settings (persisted in the user settings file)
	struct Settings : MaterialParams
	{
		bool SkinnedOnly = true;  // Default material only; per-mesh overrides ignore this filter
	};

	Settings settings;

	/** @brief Draws the material model combo, option combos and (unless a_modelOnly) parameter sliders for one parameter set. @return true if edited. */
	static bool DrawMaterialParamsEditor(MaterialParams& a_params, bool a_modelOnly = false);

	/** @brief Whether the default material applies to a mesh with no override and no NIF extra data. */
	static bool DefaultAppliesTo(bool a_skinned, bool a_additive);

	static const RE::BSFixedString NiExtraDataName_AnisotropicAlphaMaterial;
	static const RE::BSFixedString NiExtraDataName_UVScale;

	ID3D11ShaderResourceView* drawStretchSRV = nullptr;
	ID3D11ShaderResourceView* boundStretchSRV = nullptr;

	virtual bool IsCore() const override { return true; };
};
