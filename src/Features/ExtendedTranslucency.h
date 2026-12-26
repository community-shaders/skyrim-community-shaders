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
				T("feature.extended_translucency.key_feature_3", "Per-material override support via NIF extra data"),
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
		Disabled = 0,                         // In user settings, 0 means 'Disabled'
		RimLight = 1,                         // Legacy naive rim edge (no physical model)
		IsotropicFabric = 2,                  // Legacy 1D alpha / |v.n| model
		AnisotropicFabric = 3,                // Legacy 2D fabric model (kept unchanged for compatibility/comparison)
		AnisotropicFabricRefined = 4,         // Refined exact 2D elliptical multi-ply fabric (no stretch)
		AnisotropicFabricUVStretch = 5,       // Refined 2D fabric + UV-to-world static/dynamic stretch
		AnisotropicFabricDynamicStretch = 6,  // Refined 2D fabric + dynamic skinning stretch (ModelPosition vs WorldPosition)
		IsotropicFiberWeb = 7,                // Refined isotropic planar fiber web (Ramanujan E(sin theta)/mu, no stretch)
		IsotropicFiberWebUVStretch = 8,       // Refined isotropic planar fiber web + UV-to-world areal stretch
		BeerLambertSlab = 9,                  // Homogeneous absorbing/scattering Beer-Lambert slab
		DielectricGlass = 10,                 // Thin glass/acrylic pane (Snell refraction + double-interface Schlick Fresnel)
		Count = 11,

		DescriptorUseDefault = 0,  // In ExtraFeatureDescriptor, 0 means 'UseDefault' instead of 'Disabled'
		DescriptorDisabled = 31,   // In ExtraFeatureDescriptor, value >= Count means 'Disabled'
	};

	static constexpr uint32_t ExtraFeatureDescriptorShift = 16;
	static constexpr uint32_t ExtraFeatureDescriptorMask = 0x1F;
	static constexpr uint32_t VertexStretchSlot = 121;

	// Settings in both CPU and GPU constant buffer (mirrors SharedData::ExtendedTranslucencySettings)
	struct alignas(16) PerFrame
	{
		uint32_t AlphaMode = MaterialModel::AnisotropicFabric;
		float AlphaReduction = 0.15f;
		float AlphaSoftness = 0.f;
		float AlphaStrength = 0.f;
		float ThreadThickness = 1.0f;
		float StretchStrength = 1.0f;
		uint32_t UseNormalMap = 0;
		float GlassIOR = 1.5f;
	};
	static_assert(sizeof(PerFrame) == 32);

	// Settings only in CPU
	struct Settings : PerFrame
	{
		bool SkinnedOnly = true;
	};

	Settings settings;

	/** @brief Returns the per-frame settings data for upload to the GPU constant buffer. */
	const PerFrame& GetCommonBufferData() { return settings; }

	static const RE::BSFixedString NiExtraDataName_AnisotropicAlphaMaterial;
	static const RE::BSFixedString NiExtraDataName_UVScale;

	ID3D11ShaderResourceView* drawStretchSRV = nullptr;
	ID3D11ShaderResourceView* boundStretchSRV = nullptr;

	virtual bool IsCore() const override { return true; };
};
