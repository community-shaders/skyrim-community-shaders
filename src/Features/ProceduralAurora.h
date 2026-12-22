#pragma once

#include "Buffer.h"
#include "Snapshot/FrameSnapshot.h"

#include <atomic>
#include <chrono>

struct ProceduralAurora : Feature
{
public:
	virtual inline std::string GetName() override { return "Procedural Aurora"; }
	virtual std::string GetDisplayName() override { return T("feature.procedural_aurora.name", "Procedural Aurora"); }
	virtual inline std::string GetShortName() override { return "ProceduralAurora"; }
	virtual inline std::string_view GetShaderDefineName() override { return "PROCEDURAL_AURORA"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.procedural_aurora.description", "Replaces the flat vanilla aurora with an animated, procedurally generated aurora painted into the sky."),
			{ T("feature.procedural_aurora.key_feature_1", "Living curtains that sway, ripple and breathe, with soft rays, haze and a glow above"),
				T("feature.procedural_aurora.key_feature_2", "A corona of rays overhead on strong nights, or every night"),
				T("feature.procedural_aurora.key_feature_3", "Shown whenever the vanilla aurora would be, with an optional new aurora each night and rare strong storms"),
				T("feature.procedural_aurora.key_feature_4", "Simple choices for colors, motion, size and detail, each with a Custom option for exact values") } };
	}

	/** @brief Only the sky shader draws the aurora; the vanilla ribbons are culled on the CPU instead. */
	virtual bool HasShaderDefine(RE::BSShader::Type shaderType) override
	{
		return shaderType == RE::BSShader::Type::Sky;
	}

	/** @brief True for vanilla aurora ribbons ("Aurora:N", "AuroraGB:N", ...); other models in the aurora slot (Sovngarde, Blood Moon) use other names. */
	static bool IsVanillaAuroraRibbon(const char* shapeName) { return shapeName && _strnicmp(shapeName, "Aurora", 6) == 0; }

	struct Settings
	{
		bool Enabled = true;
		float Brightness = 0.92f;
		float Speed = 0.3f;  // real auroras drift slowly; storms speed up on their own
		float RayStrength = 0.3f;
		float Softness = 0.35f;
		float Haze = 0.9f;
		float Nebula = 0.8f;
		float FringeAmount = 0.75f;        // set by the color preset
		float CrownStart = 0.22f;          // set by the color preset
		bool NewPatternEachNight = false;  // off: the same aurora every night, like vanilla
		float GreatStormChance = 0.2f;
		bool SurpriseColors = false;  // a random color preset each night
		int CoronaMode = 1;           // 0 off, 1 strong nights, 2 every night
		float CoronaStrength = 0.7f;
		int CurtainCount = 7;
		float CurtainSize = 0.8f;
		std::array<float, 3> FringeColor = { 0.70f, 1.00f, 0.50f };
		std::array<float, 3> BodyColor = { 0.15f, 1.00f, 0.45f };
		std::array<float, 3> CrownColor = { 1.00f, 0.28f, 0.42f };
		// Editor IDs; the defaults are realms whose own sky model sits in the aurora slot
		std::vector<std::string> DisabledWorldspaces = std::vector<std::string>(Util::kOtherRealms.begin(), Util::kOtherRealms.end());
	} settings;

	struct alignas(16) CommonBufferData
	{
		float4 FringeColor;
		float4 BodyColor;
		float4 CrownColor;
		float Brightness;
		float Time;  // animation clock: speed and night strength applied, reset each in-game night
		float Softness;
		float RayStrength;
		float Seed;
		float CoronaAmount;  // corona brightness tonight, 0 hides it
		uint Enabled;
		float pad0;
		float3 Atmosphere;  // x: vanilla aurora visibility, y: haze, z: nebula glow
		float CurtainSize;
		float CurtainCount;
		float3 BodyDisplayColor;
		float4 RibbonMotion[7];  // per curtain, worked out once a frame: x sway, y breathe, z swell, w ripple angle
		float4 CoronaMotion;     // xy: drift, z: breath, w: rock angle
		float4 SkyMotion;        // x: surge, y: corona side angle, z: corona pulse
	};
	STATIC_ASSERT_ALIGNAS_16(CommonBufferData);
	static_assert(sizeof(CommonBufferData) == 256, "ProceduralAurora::CommonBufferData must match ProceduralAuroraSettings in SharedData.hlsli");

	/**
	 * @brief Culls the vanilla aurora ribbons while the feature is enabled (restoring them when it is not) and reads
	 * their fade. Runs on the main thread after Sky::UpdateColors.
	 */
	void OnSkyUpdate(RE::Sky* a_sky);

	/** @brief Whether the procedural aurora replaces the vanilla one; off while Effects 11 owns the aurora. */
	bool IsActive() const;

	/**
	* @brief Procedural Aurora's snapshot block: what OnSkyUpdate read, captured on the game thread. The day count and the pause
	* come from the snapshot's core fields.
	*/
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::ProceduralAurora;

		float vanillaVisibility = 0.0f;  // the ribbons' material alpha, 0 to 1
		bool inOtherRealm = false;       // the player's worldspace is in DisabledWorldspaces
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block. Registered with Snapshot::RegisterCapture in PostPostLoad. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	virtual void PostPostLoad() override;

	/** @brief Packs the settings for the shared feature constant buffer (SharedData::proceduralAuroraSettings). Once per frame. */
	CommonBufferData GetCommonBufferData();
	/** @brief Builds the block and advances the animation clock: GetCommonBufferData's first call of a frame. */
	CommonBufferData PackCommonBufferData();

	/** @brief Draws the settings: a few simple choices, each with a Custom option that opens its exact sliders. */
	virtual void DrawSettings() override;

	bool HasDebugSection() const override { return true; }

	/** @brief Tonight's roll and the live values sent to the shader, for testing. */
	void DrawDebugSection() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

private:
	/** @brief What the current night looks like: a storm level and the colors it uses. */
	struct Night
	{
		float storm = 0.7f;
		std::array<float, 3> fringe{};
		std::array<float, 3> body{};
		std::array<float, 3> crown{};
		float fringeAmount = 0.0f;
		float crownStart = 0.0f;
		int colorPreset = -1;  // -1: the colors from the settings
	};

	/** @brief Rolls the current night's storm level and colors from the snapshot's in-game day count. */
	Night GetNight() const;

	/** @brief The snapshot's in-game night number; it rolls over at noon so a night keeps its look past midnight. 0 before the first snapshot. */
	static uint32_t GetNightIndex();

	/** @brief Index of the color preset the current colors match, or -1 for custom colors. */
	int MatchPreset() const;

	/** @brief Copies a color preset into the settings. */
	void ApplyPreset(int index);
	/** @brief Game thread. Whether a_worldspace is in the game thread's copy of DisabledWorldspaces. */
	bool IsWorldspaceDisabled(const RE::TESWorldSpace* worldspace) const;
	/** @brief Any thread. Hands a copy of settings.DisabledWorldspaces to the game thread, through the game-thread queue. */
	void PublishDisabledWorldspaces();

	/** @brief Draws the Tonight summary and the Preview button. */
	void DrawTonight(const Night& night);

	/** @brief Corona brightness for a night: its mode, strength and storm level. */
	float GetCoronaAmount(float storm) const;

	/** @brief Below this the aurora counts as off. */
	static constexpr float kMinVisibility = 1.0f / 255.0f;
	/** @brief In-game days between frames that count as a time jump. */
	static constexpr double kTimeJumpDays = 1.0 / 24.0;

	float auroraVisibility = 0.0f;                 // eased visibility, shown in the menu
	double lastGameDays = -1.0;                    // day count last frame, to spot time jumps
	std::atomic<float> vanillaVisibility{ 0.0f };  // vanilla fade read in OnSkyUpdate: the ribbons' material alpha, 0 to 1
	bool ribbonsCulled = false;                    // whether OnSkyUpdate last culled the vanilla ribbons
	// Game thread. OnSkyUpdate writes them, Capture reads inOtherRealm.
	std::vector<std::string> gameDisabledWorldspaces;  // the game thread's copy of settings.DisabledWorldspaces
	bool worldspaceDisabled = false;                   // the player's worldspace is in gameDisabledWorldspaces
	bool inOtherRealm = false;                         // disabled worldspace or a weather with its own always-visible aurora
	bool realmListChanged = true;                      // the copy changed, so OnSkyUpdate checks it again
	RE::TESWorldSpace* lastWorldspace = nullptr;       // worldspace OnSkyUpdate last checked
	float curtainCount = 0.0f;                     // curtains sent to the shader, eased toward the setting so they fade

	// Menu state: which rows show Custom though their values match a choice, and the preview
	bool customColors = false;
	bool customMotion = false;
	bool customDetail = false;
	bool customStorms = false;
	bool previewing = false;
	std::chrono::steady_clock::time_point lastMenuDraw{};  // the preview stops once the menu stops drawing

	// Animation clock, advanced on the CPU so speed changes never make the pattern jump
	double animationTime = 0.0;
	std::chrono::steady_clock::time_point lastClockUpdate{};
	uint32_t clockNight = UINT32_MAX;
};
