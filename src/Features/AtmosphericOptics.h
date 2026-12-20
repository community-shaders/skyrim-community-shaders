#pragma once

#include "Buffer.h"
#include "Snapshot/FrameSnapshot.h"

#include <atomic>
#include <chrono>

struct AtmosphericOptics : Feature
{
public:
	virtual inline std::string GetName() override { return "Atmospheric Optics"; }
	virtual std::string GetDisplayName() override { return T("feature.atmospheric_optics.name", "Atmospheric Optics"); }
	virtual inline std::string GetShortName() override { return "AtmosphericOptics"; }
	virtual inline std::string_view GetShaderDefineName() override { return "ATMOSPHERIC_OPTICS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.atmospheric_optics.description", "Ice crystal halos around the sun and moons, driven by the weather."),
			{ T("feature.atmospheric_optics.key_feature_1", "22° halo, sun dogs, light pillars and tangent arcs from real ice optics"),
				T("feature.atmospheric_optics.key_feature_2", "Most common on clear days in cold regions, never in rain"),
				T("feature.atmospheric_optics.key_feature_3", "A different display each day, with rare full displays"),
				T("feature.atmospheric_optics.key_feature_4", "Moon halos and coronas that follow the phases of Masser and Secunda") } };
	}

	/** @brief The sky shader draws the halos on the vanilla sky; they stay off under Physical Sky. */
	virtual bool HasShaderDefine(RE::BSShader::Type shaderType) override
	{
		return shaderType == RE::BSShader::Type::Sky;
	}

	struct Settings
	{
		bool Enabled = true;
		bool FollowWeather = true;
		float SunBrightness = 1.0f;
		float MoonBrightness = 1.0f;
		float CoronaBrightness = 1.0f;
		float PillarBrightness = 1.0f;
		float HaloDayChance = 0.4f;  // share of days with a display in fitting weather
		float RareDisplayChance = 0.07f;
		int ForcedDisplay = 0;  // 0 rolls each day, otherwise a DayType shown every day
	} settings;

	/** @brief One display: which crystals are in the air, each 0 to 1. Matches the Display struct in AtmosphericOptics.hlsli. */
	struct Display
	{
		float ring = 0.0f;      // randomly oriented columns: the 22° halo
		float plates = 0.0f;    // horizontal plates: sun dogs, pillar, circumzenithal arc
		float columns = 0.0f;   // horizontal columns: tangent arcs
		float parhelic = 0.0f;  // the white band through the sun dogs
		float washout = 0.0f;   // thin cloud that blurs and greys everything
		float wobble = 0.0f;    // plate tilt, 0 = small crisp sun dogs
	};

	/** @brief What kind of display today has, in the order they are rolled. */
	enum class DayType : uint8_t
	{
		None,
		SunDogs,
		Ring,
		Hazy,
		Full
	};

	struct alignas(16) CommonBufferData
	{
		float4 Crystals;  // x: ring, y: plates, z: columns, w: parhelic
		float4 Look;      // x: washout, y: wobble, z: strength (weather and day), w: sun halo brightness
		float Time;
		uint Enabled;
		float2 MoonLight;  // x: Masser, y: Secunda, phase and fade
		float4 Moons;      // x: droplet size in micrometres, y: corona strength, z: pillar brightness, w: moon halo brightness
	};
	STATIC_ASSERT_ALIGNAS_16(CommonBufferData);
	static_assert(sizeof(CommonBufferData) == 64, "AtmosphericOptics::CommonBufferData must match AtmosphericOpticsSettings in SharedData.hlsli");

	/**
	* @brief Atmospheric Optics' snapshot block: the sky, weather and moon values the halos follow, captured on the game thread.
	* The day count comes from the snapshot's core fields.
	*/
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::AtmosphericOptics;

		bool inOtherRealm = false;   // the player's worldspace is a realm with its own sky (Util::kOtherRealms)
		bool sky = false;            // the sky exists; without it the values below are 0 and the moons send nothing
		bool night = false;          // the sun is low enough for the moons to take over
		bool front = false;          // a wet weather is coming in, with thin cirrostratus ahead of it
		float skyStrength = 0.0f;    // GetWeatherStrength through the weather transition with the cell's coldness, 0 out of the full sky
		float cloudiness = 0.0f;     // the cloudy weathers' share through the transition
		float coronaWeather = 0.0f;  // GetCoronaWeather through the transition
		float masserLight = 0.0f;    // each moon's seen brightness from its phase and fade, 0 when hidden
		float secundaLight = 0.0f;
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block. Registered with Snapshot::RegisterCapture in PostPostLoad. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	virtual void PostPostLoad() override;

	/** @brief Packs the current display and strength for the shared feature constant buffer. Reads only the adopted snapshot. Render thread. */
	CommonBufferData GetCommonBufferData();

	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

private:
	/** @brief How well a weather carries ice halos, 0 to 1: none in rain or thick cloud, strongest on cold clear days. */
	static float GetWeatherStrength(const RE::TESWeather* a_weather, float a_coldness);

	/** @brief Weather strength blended through the current weather transition, 0 out of the full sky. Game thread. */
	float GetSkyStrength(const RE::Sky& a_sky, const RE::PlayerCharacter* a_player);

	/**
	* @brief This day's or night's display and look at a_days (the calendar's days passed); o_spell is how much of it the passing
	* cirrus shows right now, 0 to 1.
	*/
	DayType GetDay(const Block& a_frame, float a_days, Display& o_display, float& o_spell) const;

	/** @brief In-game day number at a_days, rolling over at midnight; an offset of 0.5 rolls at noon, so a night keeps one number. */
	static uint32_t GetDayIndex(float a_days, float a_offset = 0.0f);

	/** @brief Fills the moon light, corona and moon halo values. */
	void SetMoons(const Block& a_frame, float a_days, CommonBufferData& o_data) const;

	/** @brief Thin water cloud that can carry a corona round the moons, from the weather. */
	static float GetCoronaWeather(const RE::TESWeather* a_weather);

	/** @brief Below this the halos count as off and the shader skips them. */
	static constexpr float kMinStrength = 1.0f / 255.0f;

	// Render thread.
	float strength = 0.0f;  // last strength sent to the shader, eased so it never pops
	Display shown{};        // last display sent to the shader, eased the same way
	std::chrono::steady_clock::time_point lastUpdate{};
	float lastDays = 0.0f;                        // days passed at the last update, to spot time skips
	std::atomic<DayType> today{ DayType::None };  // the last update's day, for the menu
	// Game thread. Capture keeps them.
	const RE::TESObjectCELL* coldnessCell = nullptr;  // only compared, never read
	float coldness = 0.0f;
	const RE::TESWorldSpace* realmWorldspace = nullptr;  // only compared, never read
	bool inOtherRealm = false;
};
