#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Snapshot/PresentationClock.h"
#include "Utils/Setting.h"

/**
 * @brief Wind sway for DynDOLOD tree LOD.
 *
 * Keeps a wind clock that follows the weather. The TREE_WIND define adds the vertex offset to
 * Lighting.hlsl, whose vertex stage the depth passes use too. Tree LOD casts no shadows. Drawcall Limit Fix's
 * records give each tree LOD shape its wind and bend data.
 */
struct TreeWind : Feature
{
private:
	static constexpr std::string_view MOD_ID = "195280";

public:
	TreeWind();

	struct Settings
	{
		CS::Setting<bool> Enabled = true;
		float Amplitude = 40.0f;
		float BaseSpeed = 0.2f;
		float WindSpeedGain = 0.7f;
		float BendExponent = 1.0f;
		float TreeSpread = 6.0f;
		float Flutter = 0.25f;
		float FlutterShare = 0.6f;
		float FlutterSpeed = 7.0f;
		float MinDistance = 10000.0f;
		float NearScale = 0.6f;
		float NearRampEnd = 40000.0f;
		float GustStrengthCalm = 0.5f;
		float GustRarityCalm = 40.0f;
		float GustStrengthStorm = 2.0f;
		float GustRarityStorm = 4.0f;
		float GustWindCalm = 0.15f;
		float GustWindStorm = 0.6f;
		float GustRainy = 1.0f;
		float GustSnow = 0.85f;
		float GustCloudy = 0.35f;
		CS::Setting<bool> TreeModSupport = true;
	};

	/** @brief Mirrors TreeWindCB in TreeWind.hlsli. Not alignas(16): a member copy would pad TreeWind (C4324). */
	struct WindCB
	{
		float4 Wind;    // phase, previous phase, wind speed 0-1, wind angle (radians)
		float4 Params;  // amplitude, near distance, enabled, unused
		float4 Shape;   // bend exponent, use bend weights, flutter strength, per-tree phase spread
		float4 Detail;  // flutter share, flutter speed, near scale, near ramp end
		float4 Gusts;   // gust strength, gust rarity, unused, unused
	};
	static_assert(sizeof(WindCB) % 16 == 0);

	enum class Preset
	{
		Gentle,
		Default,
		Windy
	};

	Settings settings;

	virtual inline std::string GetName() override { return "Tree Wind"; }
	virtual inline std::string GetDisplayName() override { return T("feature.tree_wind.name", "Tree Wind"); }
	virtual inline std::string GetShortName() override { return "TreeWind"; }
	virtual inline std::string_view GetShaderDefineName() override { return "TREE_WIND"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type t) override
	{
		return t == RE::BSShader::Type::Lighting || t == RE::BSShader::Type::Utility || t == RE::BSShader::Type::DistantTree;
	}
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.tree_wind.description", "Lets the distant tree LOD sway in the wind."),
			{ T("feature.tree_wind.key_feature_1", "Sway follows the weather: gentle in clear skies, strong gusts in storms."),
				T("feature.tree_wind.key_feature_2", "Each tree bends from its base and keeps its own timing.") } };
	}

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Stands down when the old Windswept Tree LOD plugin is installed, which sways the same trees. */
	virtual void PostPostLoad() override;

	/** @brief Advances the wind clock and sets the wind block, once per render frame. */
	virtual void BeginRender() override;

	/** @brief For Drawcall Limit Fix's tree LOD rows. Render thread. */
	const WindCB& FrameWind() const { return frameWind; }

	void ApplyPreset(Preset a_preset);

private:
	WindCB frameWind{};

	double phase = 0.0;
	double prevPhase = 0.0;
	Snapshot::PresentationClock::GameClock windClock;

	// Shown on the settings page
	float statusWind = 0.0f;
	float statusStorminess = 0.0f;
	float statusGust = 0.0f;
};
