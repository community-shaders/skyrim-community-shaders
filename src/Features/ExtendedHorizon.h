#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Snapshot/FrameSnapshot.h"

/** @brief Extends the exterior's own LOD water past the far plane. Based on hakasapl/HorizonFix. */
struct ExtendedHorizon : Feature
{
	std::string GetName() override { return "Extended Horizon"; }
	std::string GetDisplayName() override { return T("feature.extended_horizon.name", "Extended Horizon"); }
	std::string GetShortName() override { return "ExtendedHorizon"; }
	std::string_view GetShaderDefineName() override { return "EXTENDED_HORIZON"; }
	bool HasShaderDefine(RE::BSShader::Type t) override
	{
		return t == RE::BSShader::Type::Water || t == RE::BSShader::Type::Sky || t == RE::BSShader::Type::ImageSpace;
	}
	std::string_view GetCategory() const override { return FeatureCategories::kWater; }
	bool IsCore() const override { return true; }

	/** @brief Describes the distant water feature in the settings header. */
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.extended_horizon.summary", "Extends distant water to the horizon in allowed worldspaces. Use Scene Manager to adjust settings per worldspace."), {} };
	}

	struct UserSettings
	{
		bool Enabled = false;
		std::vector<std::string> AllowedWorldspaces = { "Tamriel", "DLC2SolstheimWorld" };
		bool OverrideWaterHeight = false;
		float WaterHeight = 0.0f;
		// Integer layout controls snap between scenes instead of rebuilding at every blend step.
		int WaterSkirtRadius = 2000000;
		int WaterSkirtRimQuality = 0;
	} userSettings;

	struct alignas(16) Settings
	{
		float farWaterDistance = 0.0f;
		float3 pad = {};
	};
	STATIC_ASSERT_ALIGNAS_16(Settings);

	void DrawSettings() override;
	void SaveSettings(json& o_json) override;
	void LoadSettings(json& o_json) override;
	void RestoreDefaultSettings() override;

	/** @brief Binds the water vertex shader settings and the skirt-only depth state. */
	void PostPostLoad() override;
	/** @brief Listens for map menu changes even while the world is paused. */
	void DataLoaded() override;
	/** @brief Releases geometry belonging to the previous game. */
	void GameReset() override;
	/** @brief Sends changes to the resolved scene settings to the game thread. */
	void Reset() override;
	/** @brief Places and culls the skirt on the main thread before scene traversal. */
	void OnSkyUpdate();

	/** @brief Extended Horizon's snapshot block: what the skirt shows and the worldspace's own height, captured on the game thread. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::ExtendedHorizon;

		float farWaterDistance = 0.0f;  // the skirt's radius while it is shown, else 0
		float automaticHeight = 0.0f;   // the exterior's LOD water height
		bool hasHeight = false;         // automaticHeight is usable
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block. Registered with Snapshot::RegisterCapture in PostPostLoad. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	/** @brief A positive distance enables far-water shading only while the skirt is present. */
	Settings GetCommonBufferData() const;

	static constexpr auto kTileName = "CS_ExtendedHorizon_Water";

private:
	static constexpr float kMaxHeight = 1000000.0f;
	static float GetLODWaterHeight(const RE::TESWorldSpace* world);
};
