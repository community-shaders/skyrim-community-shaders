#pragma once

#include <winrt/base.h>

/** @brief Enhances water rendering with realistic caustics and underwater lighting effects. */
struct WaterEffects : Feature
{
public:
	winrt::com_ptr<ID3D11ShaderResourceView> causticsView;
	virtual inline std::string GetName() override { return "Water Effects"; }
	virtual std::string GetDisplayName() override { return T("feature.water_effects.name", "Water Effects"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "WaterEffects"; }
	virtual inline std::string_view GetShaderDefineName() override { return "WATER_EFFECTS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kWater; }

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.water_effects.description", "Water Effects enhances water rendering with realistic caustics and underwater lighting effects.\nThis feature adds dynamic light patterns and improved water visual quality."),
			{ T("feature.water_effects.key_feature_1", "Realistic water caustics"),
				T("feature.water_effects.key_feature_2", "Enhanced underwater lighting"),
				T("feature.water_effects.key_feature_3", "Dynamic light patterns on water surfaces"),
				T("feature.water_effects.key_feature_4", "Improved water visual fidelity"),
				T("feature.water_effects.key_feature_5", "Atmospheric underwater effects") } };
	};

	struct WaterSurfaceSnapshot
	{
		struct Rect
		{
			float centerX;
			float centerY;
			float halfX;
			float halfY;
		};
		float surfaceZ;
		std::vector<Rect> rects;
		float sphereX = 0.0f;
		float sphereY = 0.0f;
		float sphereRadius = 0.0f;
		bool hasSphere = false;
	};
	std::vector<WaterSurfaceSnapshot> waterSurfaceSnapshot;
	std::uint32_t frameCounter = 0;
	std::uint32_t snapshotFrame = 0xFFFFFFFFu;

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	void SnapshotWaterSurfaces();

	/** @brief Loads the water caustics DDS texture from disk. */
	virtual void SetupResources() override;

	/** @brief Binds the caustics texture SRV to the pixel shader for the current frame. */
	virtual void Prepass() override;

	virtual bool IsCore() const override { return true; };
};
