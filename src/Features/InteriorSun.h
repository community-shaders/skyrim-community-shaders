#pragma once
#include "InteriorSunWindows.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

struct InteriorSun : Feature
{
public:
	InteriorSun();

	virtual inline std::string GetName() override { return "Interior Sun"; }
	virtual std::string GetDisplayName() override { return T("feature.interior_sun.name", "Interior Sun"); }
	virtual inline std::string GetShortName() override { return "InteriorSun"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.interior_sun.description", "Allows for the sun and moon to cast light and shadows into interior spaces."),
			{ T("feature.interior_sun.key_feature_1", "Functions only for explicitly enabled interiors"),
				T("feature.interior_sun.key_feature_2", "Utilizes existing sun, moon, and weather systems"),
				T("feature.interior_sun.key_feature_3", "Includes an option to force double-sided rendering for unprepared interiors"),
				T("feature.interior_sun.key_feature_4", "Fixes geometry culling issues that cause light leakage") } };
	};

	/** @brief Draws the ImGui settings UI for Interior Sun configuration. */
	virtual void DrawSettings() override;
	bool HasDebugSection() const override { return true; }
	/** Lists the window rules Drawcall Limit Fix applies inexactly. */
	void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	/** @brief Installs the hooks and patches that give interiors a sun. */
	virtual void PostPostLoad() override;
	/** @brief Takes whether the render's cell has the sun from its snapshot. */
	virtual void BeginRender() override;
	/** @brief Utility takes the define from the shader cache. */
	std::string_view GetShaderDefineName() override { return loaded ? "INTERIOR_SUN_WINDOWS" : ""; }
	bool HasShaderDefine(RE::BSShader::Type a_type) override
	{
		return loaded && (a_type == RE::BSShader::Type::Lighting || a_type == RE::BSShader::Type::ImageSpace);
	}
	/** @brief Declares Drawcall Limit Fix's window entry maps on the render graph. */
	void SetupResources() override;

	/** @brief Loads the window texture mappings. */
	virtual void DataLoaded() override { LoadWindowTextures(); }

	struct Settings
	{
		CS::Setting<bool> ForceDoubleSidedRendering = true;
		CS::Setting<float> InteriorShadowDistance = 5000.0f;
		float WindowGlowMultiplier = 1.0f;
		// The sun enters a room only by its mapped windows and, with DetectOpenings, by the holes in its shell.
		// With DetectOpenings off, a room without mapped windows keeps its usual sunlight.
		CS::Setting<bool> WindowShadows = true;
		CS::Setting<bool> DetectOpenings = false;  // only with WindowShadows
		CS::Setting<bool> TraceOpeningRims = false;
		CS::Setting<float> MinimumOpeningWidth = 16.0f;
		CS::Setting<float> MaximumOpeningWidth = 0.0f;
		CS::Setting<float> MinimumDepthDrop = 64.0f;
		CS::Setting<int> MinimumRimCoverage = 60;
		float GlobalDirectionalIntensity = 1.0f;
		float InteriorDirectionalIntensity = 1.0f;
		float GlobalVolumetricIntensity = 1.0f;
		float InteriorVolumetricIntensity = 1.0f;

		/** @brief Directional multiplier for a cell: global times scene-preset intensity when interior sun is active, else 1. */
		float GetDirectionalIntensity(bool active) const { return active ? GlobalDirectionalIntensity * InteriorDirectionalIntensity : 1.0f; }
		/** @brief Volumetric multiplier for a cell: global times scene-preset intensity when interior sun is active, else 1. */
		float GetVolumetricIntensity(bool active) const { return active ? GlobalVolumetricIntensity * InteriorVolumetricIntensity : 1.0f; }
	};

	Settings settings;

	// The render side's: set at BeginRender from the snapshot it draws.
	std::atomic<bool> isInteriorWithSun = false;

	/** @brief Hook that intercepts world space queries to enable/disable interior sun based on cell flags. */
	struct GetWorldSpace
	{
		static RE::TESWorldSpace* thunk(RE::TES* tes);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief Checks whether a cell is an interior with sunlight shadow flags enabled.
	 * @param cell The cell to check.
	 * @return True if the cell is an interior configured for sun and sky lighting with sunlight shadows.
	 */
	static bool CellHasSun(const RE::TESObjectCELL* cell);

	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::InteriorSun;

		bool cellHasSun = false;       // CellHasSun of the TES's interior cell
		bool unculledCasters = false;  // Settings::ForceDoubleSidedRendering
		// The settings of the same names, for the window entry maps.
		bool windows = false;  // Settings::WindowShadows
		bool detectOpenings = false;
		bool traceOpeningRims = false;
		float minimumOpeningWidth = 0.0f;
		float maximumOpeningWidth = 0.0f;
		float minimumDepthDrop = 0.0f;
		std::uint32_t minimumRimCoverage = 0;
		std::uint32_t cell = 0;  // the interior cell's form
		bool operator==(const Block&) const = default;
	};

	/** @brief Game thread. */
	static void Capture(Snapshot::Builder& a_builder);
	/** @brief Returns whether this feature is loaded and the current cell has interior sun enabled. */
	bool IsActiveInteriorSun() const { return loaded && isInteriorWithSun.load(); }
	/** @brief Directional-light multiplier for the current cell, folded into Linear Lighting's directional multiplier. */
	float GetDirectionalIntensity() const { return settings.GetDirectionalIntensity(IsActiveInteriorSun()); }
	/** @brief Volumetric multiplier for the current cell, applied to vanilla volumetric lighting and height-fog scattering. */
	float GetVolumetricIntensity() const { return settings.GetVolumetricIntensity(IsActiveInteriorSun()); }
	/** @brief Scales the game's volumetric lighting intensity after Sky::UpdateColors blends it for the frame. */
	void OnSkyUpdateColors();
	virtual bool IsCore() const override { return true; };

private:
	/** @brief Reads Data/SKSE/Plugins/CommunityShaders/InteriorSun/InteriorSunWindows.json. */
	void LoadWindowTextures();
	// Gives the loaded rules their codes, mesh classes and pane textures (InteriorSunWindows.h).
	void IndexWindowRules();

	enum class CellFlagExt : uint16_t
	{
		kSunlightShadows = 1 << 15,
	};

	float* gShadowDistance = nullptr;
	float* gInteriorShadowDistance = nullptr;

	static RE::TESWorldSpace* enableInteriorSun;
	static RE::TESWorldSpace* disableInteriorSun;

	/** @brief Game thread, at each capture. */
	void UpdateInteriorShadowDistance(bool a_sunlitInterior);
};
