#pragma once

#include "Feature.h"
#include "RenderGraph/GraphResources.h"

class BSLightingShaderMaterialPBR;

/** @brief True when material's dynamic type is exactly T; GetFeature() and property flags cannot tell PBR materials from vanilla ones. */
template <class T>
bool IsMaterialOfType(const RE::BSShaderMaterial* material)
{
	static const auto* vtable = [] {
		const T probe{};
		return *reinterpret_cast<const void* const*>(&probe);
	}();
	return material != nullptr && *reinterpret_cast<const void* const*>(material) == vtable;
}

/** @brief The engine's default land texture, used where a land quad names none. */
RE::TESLandTexture* GetDefaultLandTexture();

struct GlintParameters
{
	bool enabled = false;
	float screenSpaceScale = 1.5f;
	float logMicrofacetDensity = 40.f;
	float microfacetRoughness = .015f;
	float densityRandomization = 2.f;
};

/**
 * @brief Feature that replaces Skyrim's legacy material system with physically-based rendering.
 *
 * Mod authors can supply PBR texture sets (roughness, metallic, displacement, etc.)
 * that are interpreted in a physically correct BRDF, producing realistic surface
 * response to lighting across all weather and time-of-day conditions.
 */
struct TruePBR : Feature
{
public:
	/** @brief Returns the internal name of the feature. */
	virtual std::string GetName() override { return "True PBR"; }
	/** @brief Returns the user-facing translated display name. */
	virtual std::string GetDisplayName() override { return T("feature.true_pbr.name", "True PBR"); }
	/** @brief Returns the short identifier used in logs and shader defines. */
	virtual std::string GetShortName() override { return "TruePBR"; }
	/** @brief Returns the feature category for menu grouping. */
	virtual std::string_view GetCategory() const override { return FeatureCategories::kMaterials; }
	/** @brief Indicates this is a core feature bundled with the main mod. */
	virtual bool IsCore() const override { return true; }
	/** @brief Indicates this feature appears in the in-game settings menu. */
	virtual bool IsInMenu() const override { return true; }
	/** @brief Suppresses the fail-to-load message for this always-available feature. */
	virtual bool DrawFailLoadMessage() const override { return false; }

	/** @brief Returns a human-readable summary and bullet-point list of feature capabilities. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return std::make_pair(
			"True PBR replaces Skyrim's legacy material system with physically-based rendering. "
			"Mod authors can supply PBR texture sets (roughness, metallic, displacement, etc.) "
			"that are interpreted in a physically correct BRDF, producing realistic surface "
			"response to lighting across all weather and time-of-day conditions.",
			std::vector<std::string>{
				"Physically-based BRDF (energy-conserving specular & diffuse)",
				"Roughness, metallic, and displacement map support",
				"Clearcoat, subsurface scattering, and fuzz layers",
				"Procedural glint rendering for sparkle effects",
				"Full landscape and decal PBR support" });
	}

	/** @brief Draws the ImGui settings UI for PBR texture sets and material objects. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	/** @brief Loads PBR texture set and material object configurations from disk. */
	virtual void SetupResources() override;
	/** @brief Once the render graph is up: publishes the glints noise. */
	virtual void PostSetupResources() override;
	/** @brief Installs the hooks for PBR materials, land, decals and material objects. */
	virtual void PostPostLoad() override;
	/** @brief Puts the default PBR land texture set in. */
	virtual void DataLoaded() override;
	/** @brief Gives the default land texture its own texture set back: the game keeps that texture when it frees its forms. */
	virtual void FormsUnloading() override;
	virtual void FormsReloaded() override;

	/**
	 * @brief Serializes current PBR settings to JSON.
	 * @param o_json Output JSON object to write settings into.
	 */
	virtual void SaveSettings(json& o_json) override;
	/**
	 * @brief Deserializes PBR settings from JSON.
	 * @param o_json Input JSON object to read settings from.
	 */
	virtual void LoadSettings(json& o_json) override;
	/** @brief Resets all PBR settings to their default values. */
	virtual void RestoreDefaultSettings() override;

	struct alignas(16) Settings
	{
		float VertexAOStrength = 1.0f;
		uint EnableMicroShadows = 1;
		float MicroShadowStrength = 1.0f;
		uint pad;
	};
	STATIC_ASSERT_ALIGNAS_16(Settings);
	static_assert(sizeof(Settings) == 16);

	Settings settings;

	/** @brief When true, logs each PBR JSON file path during load. Off by default. */
	bool enableVerboseJsonLogging = false;

	/**
	 * @brief Sets up PBR landscape materials for all quads of a land cell.
	 *
	 * Scans the land's texture sets for PBR configurations and, if any are found,
	 * creates BSLightingShaderMaterialPBRLandscape instances for each quad.
	 *
	 * @param land The land object whose material to set up.
	 * @return True if PBR materials were applied, false if no PBR texture sets were found.
	 */
	bool TESObjectLAND_SetupMaterial(RE::TESObjectLAND* land);
	/** @brief True when TESObjectLAND_SetupMaterial gives this land PBR materials, i.e. any of its quads uses a PBR texture set. */
	bool IsPBRLand(const RE::TESObjectLAND* land);
	/**
	 * @brief Converts a generated grass material to PBR.
	 *
	 * @param sourceProperty Source lighting property containing the PBR material.
	 * @param grassProperty Generated grass property to update.
	 */
	void SetupGrassMaterial(RE::BSLightingShaderProperty* sourceProperty, RE::BSLightingShaderProperty* grassProperty);

	/** @brief Match the PBR PerMaterial layout at b1 in RunGrass.hlsl. */
	struct GrassPBRConstants
	{
		uint32_t flags;
		float params1[3];  // roughness scale, specular level, emissive scale: 1 here, Linear Lighting's is the frame's
		float params2[4];
		float params3[4];
		float params4[4];
		float params5[4];
		bool operator==(const GrassPBRConstants&) const = default;
	};
	static_assert(sizeof(GrassPBRConstants) == 80 && offsetof(GrassPBRConstants, params4) == 48 && offsetof(GrassPBRConstants, params5) == 64);

	/** @brief Return a PBR grass material's PerMaterial constants. */
	static GrassPBRConstants GetGrassPBRConstants(const BSLightingShaderMaterialPBR* material);

	/** @brief Random numbers for each texel and its three neighbours, two half floats in each channel (Common/Glints/Glints2023.hlsli). */
	static constexpr std::string_view kGlintsNoiseId = "TruePBR::GlintsNoise";
	std::unique_ptr<GraphResources::Texture2D> glintsNoise;

	/** @brief First pixel texture register of TruePBR's own slots, and how many: the landscape displacement layers (t80-t85), then RMAOS (t86-t91). */
	static constexpr uint32_t FirstExtendedTexture = 80;
	static constexpr uint32_t NumExtendedTextures = 12;

	/**
	 * @brief Pre-compiles all PBR-specific lighting shader permutations.
	 * @param shader The BSShader whose PBR permutations to generate.
	 */
	virtual void GenerateShaderPermutations(RE::BSShader* shader) override;

	struct PBRTextureSetData
	{
		float roughnessScale = 1.f;
		float displacementScale = 1.f;
		float specularLevel = 0.04f;

		RE::NiColor subsurfaceColor;
		float subsurfaceOpacity = 0.f;
		float subsurfaceBalance = 0.75f;
		bool thinSurface = false;
		bool foliage = false;
		float thinSurfaceSpecularWeight = 0.5f;
		float thinSurfaceBackSpecularWeight = 0.5f;
		float thinSurfaceBackRoughnessScale = 1.f;

		RE::NiColor coatColor = { 1.f, 1.f, 1.f };
		float coatStrength = 1.f;
		float coatRoughness = 1.f;
		float coatSpecularLevel = 0.04f;
		float innerLayerDisplacementOffset = 0.f;

		RE::NiColor fuzzColor;
		float fuzzWeight = 0.f;
		float fuzzRoughness = -1.f;
		bool fuzzRoughnessTexture = false;

		GlintParameters glintParameters;
	};

	/** @brief Loads all PBR texture set configurations from JSON files in Data/PBRTextureSets. */
	void SetupTextureSetData();
	/**
	 * @brief Looks up PBR texture set data by the form's editor ID.
	 * @param textureSet The texture set form to look up.
	 * @return Pointer to the PBR data if found, nullptr otherwise.
	 */
	PBRTextureSetData* GetPBRTextureSetData(const RE::TESForm* textureSet);
	/**
	 * @brief Checks whether a texture set has an associated PBR configuration.
	 * @param textureSet The texture set form to check.
	 * @return True if PBR data exists for this texture set.
	 */
	bool IsPBRTextureSet(const RE::TESForm* textureSet);

	/**
	 * @brief Replaces the default land texture set with a PBR variant if one named "DefaultPBRLand" exists.
	 *
	 * Game thread, once per load of the game's data.
	 */
	void SetupDefaultPBRLandTextureSet();

	std::unordered_map<std::string, PBRTextureSetData> pbrTextureSets;
	RE::BGSTextureSet* defaultPbrLandTextureSet = nullptr;
	bool defaultLandTextureSetReplaced = false;
	RE::BGSTextureSet* vanillaLandTextureSet = nullptr;  // what the default land texture had before; the game's own, never freed
	std::string selectedPbrTextureSetName;
	PBRTextureSetData* selectedPbrTextureSet = nullptr;

	struct PBRMaterialObjectData
	{
		std::array<float, 3> baseColorScale = { 1.f, 1.f, 1.f };
		float roughness = 1.f;
		float specularLevel = 1.f;

		GlintParameters glintParameters;
		int32_t bindingIndex = 0;  // Runtime-only index for vanilla meshes with a configured PBR projection.
	};

	/** @brief What Lighting.hlsl's PBR_MATO reads of a material object: a row of Drawcall Limit Fix's table. */
	struct alignas(16) HybridMaterial
	{
		std::array<float, 3> colorScale;
		float roughness;
		float specularLevel;
		uint32_t glintEnabled;
		uint32_t padding[2];
		std::array<float, 4> glint;
	};
	static_assert(offsetof(HybridMaterial, glint) == 32);
	static_assert(sizeof(HybridMaterial) == 48);
	using HybridMaterials = std::vector<HybridMaterial>;
	/** @brief Every material object's values by bindingIndex, published whole. Null before the setup. */
	std::atomic<std::shared_ptr<const HybridMaterials>> hybridMaterials;

	// GetRenderPasses reserves bit 4 for batching. Only the pixel descriptor uses it for deferred rendering.
	static constexpr uint32_t PassPbrMato = 1u << 4;

	/** @brief The geometry extra data naming a hybrid mesh's material object, its bindingIndex. */
	static constexpr const char* kMaterialObjectKey = "CS_PBRMaterialObject";
	/** @brief Returns the geometry extra-data key for the projected material's binding index. */
	const RE::BSFixedString& GetMaterialObjectKey() const;
	/** @brief Publishes pbrMaterialObjects as hybridMaterials. */
	void PublishMaterialObjects();

	/** @brief Loads all PBR material object configurations from JSON files in Data/PBRMaterialObjects. */
	void SetupMaterialObjectData();
	/**
	 * @brief Looks up PBR material object data by the form's editor ID.
	 * @param materialObject The material object form to look up.
	 * @return Pointer to the PBR data if found, nullptr otherwise.
	 */
	PBRMaterialObjectData* GetPBRMaterialObjectData(const RE::TESForm* materialObject);
	/**
	 * @brief Checks whether a material object has an associated PBR configuration.
	 * @param materialObject The material object form to check.
	 * @return True if PBR data exists for this material object.
	 */
	bool IsPBRMaterialObject(const RE::TESForm* materialObject);
	/** @brief Whether a property draws with a PBR material, a landscape's included. Its textures hold linear colours. */
	static bool IsPBRShaderProperty(const RE::BSShaderProperty* property);

	std::unordered_map<std::string, PBRMaterialObjectData> pbrMaterialObjects;
	std::string selectedPbrMaterialObjectName;
	PBRMaterialObjectData* selectedPbrMaterialObject = nullptr;

	RE::BGSTextureSet* currentTextureSet = nullptr;
};
