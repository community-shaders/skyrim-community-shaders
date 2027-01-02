#pragma once

#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

/** @brief Adds configurable volumetric lighting with god rays and atmospheric scattering effects. */
struct VolumetricLighting : Feature
{
public:
	/** @brief Dimensions for the volumetric lighting 3D texture. */
	struct TextureSize
	{
		int32_t Width = 320;
		int32_t Height = 192;
		int32_t Depth = 90;
		friend bool operator==(const TextureSize&, const TextureSize&) = default;
	};

	/** @brief The volume's size and the engine's VL on/off follow these, so they are CS::Setting. */
	struct Settings
	{
		CS::Setting<bool> ExteriorEnabled = true;
		CS::Setting<int32_t> ExteriorQuality = 2;
		CS::Setting<TextureSize> ExteriorCustomSize;
		CS::Setting<bool> InteriorEnabled = true;
		CS::Setting<int32_t> InteriorQuality = 2;
		CS::Setting<TextureSize> InteriorCustomSize;
	};

	VolumetricLighting();

	Settings settings;

	virtual inline std::string GetName() override { return "Volumetric Lighting"; }
	virtual std::string GetDisplayName() override { return T("feature.volumetric_lighting.name", "Volumetric Lighting"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "VolumetricLighting"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.volumetric_lighting.description", "Volumetric Lighting creates realistic light scattering effects through fog, dust, and atmospheric particles.\nThis adds dramatic god rays and atmospheric depth to both interior and exterior environments."),
			{ T("feature.volumetric_lighting.key_feature_1", "Realistic light scattering"),
				T("feature.volumetric_lighting.key_feature_2", "God rays and atmospheric effects"),
				T("feature.volumetric_lighting.key_feature_3", "Separate interior/exterior settings"),
				T("feature.volumetric_lighting.key_feature_4", "Configurable quality levels"),
				T("feature.volumetric_lighting.key_feature_5", "Enhanced atmospheric immersion") } };
	};

	virtual void SaveSettings(json&) override;
	virtual void LoadSettings(json&) override;
	virtual void RestoreDefaultSettings() override;
	/** @brief Draws the ImGui settings panel for volumetric lighting configuration. */
	virtual void DrawSettings() override;
	/** @brief Resolves the addresses of the engine's volume sizes. */
	virtual void PostPostLoad() override;
	virtual bool IsCore() const override { return true; };

	/** @brief The blurs' WINDOW define, which ties their shaders to the group counts they are dispatched with. */
	static constexpr int32_t BlurWindow = 14;

	/** @brief The volume's size for a quality (the engine's preset, or a_custom for Custom), in texels. */
	TextureSize VolumeSizeFor(int32_t a_quality, const TextureSize& a_custom) const;

	/**
	 * @brief Whether volumetric lighting runs at a location, from the adopted settings, in place of the engine's VL switch, which CS never
	 * writes. Game thread.
	 */
	bool NativeEnabled(bool a_interior, bool a_cellHasSun) const;

private:
	static const char* FromUnits(int32_t value, int32_t unitScale);
	void DrawVolumetricLightingSettings(CS::Setting<int32_t>& quality, CS::Setting<TextureSize>& customSize, bool isInterior);
	TextureSize& FetchCurrentSizeInUnits(bool interior);

	enum class Quality : uint8_t
	{
		Low,
		Medium,
		High,
		Custom,
		Count
	};

	TextureSize exteriorSizeInUnits;
	TextureSize interiorSizeInUnits;
	TextureSize defaultSizeHigh;

	TextureSize* gVolumetricLightingSizeHigh = nullptr;
	TextureSize* gVolumetricLightingSizeMedium = nullptr;
	TextureSize* gVolumetricLightingSizeLow = nullptr;
};
