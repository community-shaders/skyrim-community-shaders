#pragma once

#include "RealRain/TextureFootprint.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/AsyncShaderSet.h"

#include <winrt/base.h>

/**
 * @brief Rain as real rain looks: refractive drops near the camera (the engine's rain volume, redrawn for density), rain
 * shells that hold the streaks and haze of the drops beyond it, wind gusts that sweep sheets of rain past, and distant
 * curtains hanging from thunderstorm clouds. While Effects 11 is active its preset owns the [RAIN] settings and supplies
 * the raindrop texture.
 */
struct RealRain : Feature
{
	virtual bool IsCore() const override { return true; }

	virtual inline std::string GetName() override { return "Real Rain"; }
	virtual std::string GetDisplayName() override { return T("feature.real_rain.name", "Real Rain"); }
	virtual inline std::string GetShortName() override { return "RealRain"; }
	virtual LegacyNames GetLegacyNames() const override { return { "Rain Refraction", "RainRefraction" }; }
	virtual inline std::string_view GetShaderDefineName() override { return "REAL_RAIN"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	static constexpr UINT kRaindropTextureSlot = 80;  ///< Mirrors TexRaindropNormals in Particle.hlsl
	virtual bool HasShaderDefine(RE::BSShader::Type a_type) override;

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.real_rain.description", "Rain as real rain looks: refractive drops up close, the streaks and haze of the rain beyond them, gusts and storm curtains."),
			{ T("feature.real_rain.key_feature_1", "Refractive drops sized and falling as real rain, with Fresnel reflections from Dynamic Cubemaps"),
				T("feature.real_rain.key_feature_2", "Rain shells that fill the air with the streaks and grey veil of real rain"),
				T("feature.real_rain.key_feature_3", "Wind gusts that sweep sheets of rain past, and rain curtains hanging from thunderstorm clouds"),
				T("feature.real_rain.key_feature_4", "Driven by the Effects 11 preset and its enbraindrops.png while Effects 11 is active") } };
	}

	// Drops
	static constexpr float kMinMotionStretch = 0.01f;
	static constexpr float kMaxMotionStretch = 3.0f;
	/** @brief Drop fall speeds are multiples of 1 / kFallSpeedSteps of the reference drop's. Mirrors Raindrop::SpeedSteps in Raindrop.hlsli. */
	static constexpr int kFallSpeedSteps = 8;
	static constexpr float kMinVisibility = 1.0f;
	/** @brief High because daylight needs much more gain than night for drops to show against a bright backdrop. */
	static constexpr float kMaxRainVisibility = 256.0f;
	/** @brief Range of the overall multiplier on Rain Visibility, so one setting scales every time of day's value. */
	static constexpr float kMinRainVisibilityFactor = 0.25f;
	static constexpr float kMaxRainVisibilityFactor = 16.0f;
	/** @brief Range of the contrast between the ground and sky seen through a drop; 1 is physical. */
	static constexpr float kMinRainContrast = 1.0f;
	static constexpr float kMaxRainContrast = 3.0f;
	static constexpr int kMaxDropDensity = 16;
	static constexpr float kMinRainRate = 0.5f;
	static constexpr float kMaxRainRate = 100.0f;
	/** @brief Rain rate in mm/h (heavy rain) at which exactly DropDensity copies are drawn. */
	static constexpr float kReferenceRainRate = 25.0f;
	/** @brief Clamp for a weather's precipitation density; vanilla uses 1 for rain and 2 for storms. */
	static constexpr float kMaxWeatherDensity = 10.0f;

	// Shells
	/** @brief Above this the shell streaks merge into a flat grey sheet. */
	static constexpr float kMaxShellVisibility = 6.0f;
	static constexpr float kMinShellDensity = 0.05f;
	static constexpr float kMaxShellDensity = 1.0f;

	// Gusts and curtains
	static constexpr float kMaxWindGusts = 2.0f;
	/** @brief Range of the multiplier on how far the wind drives the rain sideways. */
	static constexpr float kMinWindSensitivity = 0.25f;
	static constexpr float kMaxWindSensitivity = 4.0f;
	/** @brief Share of gust squares that hold a curtain, at Curtain Amount 1: a few distinct shafts in view. */
	static constexpr float kCurtainChance = 0.08f;
	static constexpr float kMinCurtainAmount = 0.25f;
	/** @brief kCurtainChance times this stays below Raindrop::GustChance, so curtains are always the strongest sheets. */
	static constexpr float kMaxCurtainAmount = 2.6f;
	static constexpr float kMinCurtainStrength = 2.0f;
	/** @brief Solid, dark curtain cores; the default 10 gives distinct shafts the landscape still shows through. */
	static constexpr float kMaxCurtainStrength = 60.0f;
	/** @brief Weather wind (0-1) over which gusts ramp from none to full: vanilla rain sits near the start, storms near the end. */
	static constexpr float kCalmWind = 0.08f;
	static constexpr float kGustyWind = 0.23f;

	// Lights
	static constexpr uint kMaxRainLights = 8;           ///< Brightest lights at the camera that light the drops. Mirrors MaxLights in DropLight.hlsli
	static constexpr float kMinLightSoftening = 49.0f;  ///< Game units^2 (~10 cm). Mirrors MinLightDistanceSq in DropLight.hlsli
	static constexpr float kLightFadeTime = 0.3f;       ///< Real s a light takes to fade into or out of the list
	static constexpr float kLightHysteresis = 1.25f;    ///< How many times a held light's rank another must beat to take its place

	// Wind and motion
	/** @brief m/s per unit of weather wind (0-1): vanilla rain is ~6 m/s, storms ~12. */
	static constexpr float kWindSpeedScale = 60.0f;
	/** @brief Max storm wind swing from the weather's direction, radians (50 degrees). */
	static constexpr float kStormVeer = 0.87f;
	/** @brief Sideways push in m/s from a full-strength gust at a fresh sheet's middle: ~20 degree lean on heavy drops. */
	static constexpr float kGustPushSpeed = 4.0f;
	/** @brief Seconds for drops to pick up or lose a gust's push, so they ease in rather than snapping at the sheet's edge. */
	static constexpr float kGustPushResponse = 1.5f;
	/** @brief Seconds over which the camera velocity is eased. Used for streak shape and for predicting drops above the anchor height. */
	static constexpr float kCameraVelocityResponse = 1.0f;
	/** @brief m/s: a faster camera step is a teleport (fast travel, coc, a cut) and isn't counted as motion. */
	static constexpr float kMaxCameraSpeed = 50.0f;
	/** @brief Motion history samples per real second. */
	static constexpr float kMotionHistoryRate = 30.0f;
	/** @brief Motion history length in samples (~34 s), enough for the slowest drop to fall through the shells. */
	static constexpr UINT kMotionHistorySize = 1024;
	/** @brief Real s half-width of the window the drift rate is averaged over. Mirrors RainLayers::SlopeWindow in Layers.hlsl. */
	static constexpr float kSlopeWindow = 0.25f;
	/**
	 * @brief The averaged rate bends where either end of its window crosses a history sample, half a sample off the samples
	 * themselves when the window spans a whole number and a half of samples: the table steps half a sample so it holds
	 * every bend.
	 */
	static constexpr UINT kDriftStepsPerWindow = 15;
	static_assert(kSlopeWindow * 2.0f * kMotionHistoryRate == static_cast<float>(kDriftStepsPerWindow));
	/** @brief Entries in the drift table, reaching a window past the oldest sample. Mirrors RainLayers::DriftTableSize in Layers.hlsl. */
	static constexpr UINT kDriftTableSize = 2 * kMotionHistorySize + 2 * kDriftStepsPerWindow + 2;
	/**
	 * @brief Share of the wind speed the rain drifts at; wind near the ground is slower than the weather's. Drops get
	 * pushed by whatever the engine's own drift lacks.
	 */
	static constexpr float kWindDriftShare = 0.6f;

	/**
	 * @brief User settings. Enable, MotionStretch and MotionTransparency mirror Effects 11's [RAIN] keys, which replace
	 * them while it's active; the rest apply in both modes. Scene settings can override any of them per weather.
	 */
	struct Settings
	{
		bool Enable = false;
		float MotionStretch = 0.9f;
		float MotionTransparency = 0.0f;
		bool Layers = false;                ///< Draw the rain shells, which hold the drops beyond the engine's rain volume. GPU intensive
		bool Gusts = false;                 ///< Gather rain into sheets that sweep past; costs GPU time in the shells
		bool Curtains = false;              ///< Distant rain curtains in thunderstorms; needs Gusts
		float RainRate = 12.5f;             ///< mm/h at weather precipitation density 1; scaled by the weather's density
		float RainVisibility = 48.0f;       ///< Opacity gain on near drops; 1 is physical. Scene Manager sets it per time of day
		float RainVisibilityFactor = 1.0f;  ///< Multiplies Rain Visibility at every time of day
		float RainContrast = 1.5f;          ///< Contrast between the ground and sky a drop shows; 1 is physical
		int DropDensity = 8;                ///< Rain volume copies at kReferenceRainRate, including the engine's own
		float ShellVisibility = 2.0f;       ///< Opacity gain on shell streaks; 1 is physical. Scene Manager sets it per time of day
		float ShellDensity = 0.25f;         ///< Share of real rain's drop count the shells draw
		int ShellQuality = 2;               ///< 0 low, 1 medium, 2 high: how many streaks a shell pixel tests per drop size
		float WindGusts = 1.0f;             ///< Gust strength; scaled by the weather's wind
		float WindSensitivity = 1.0f;       ///< Multiplies how far the wind and gusts drive the rain sideways
		float CurtainAmount = 1.0f;         ///< Number of curtains relative to the default
		float CurtainStrength = 10.0f;      ///< Times the weather's rain a curtain's core holds
	} settings;

	/** @brief The wind the rain moves with. GetWind() is the only place it's read, so a wind feature can replace its body. */
	struct Wind
	{
		float2 direction{ 1.0f, 0.0f };  ///< Unit vector the wind blows towards, in world xy
		float speed = 0.0f;              ///< m/s
		float2 mean{ 1.0f, 0.0f };       ///< Unit mean direction the storm swings about
		float veer = 0.0f;               ///< Swing amplitude, radians: direction = mean turned by veer * StormSwing(gust time)
	};

	/** @brief Storm wind swing at a gust time, -1 to 1; two incommensurate 10-25 s periods. Mirrors Raindrop::StormSwing. */
	static float StormSwing(float a_time)
	{
		return 0.6f * std::sin(a_time * 0.27f) + 0.4f * std::sin(a_time * 0.63f + 1.3f);
	}

	/** @brief What a weather gives the rain. */
	struct WeatherRain
	{
		float density = 0.0f;  ///< Precipitation density; 0 without rain
		float storm = 0.0f;    ///< 1 with thunder and lightning
		float wind = 0.0f;     ///< Wind speed, 0-1
		bool operator==(const WeatherRain&) const = default;
	};

	/** @brief The weather's sky and vanilla cloud colours, as the game holds them. */
	struct SkyColors
	{
		bool full = false;  ///< The sky is drawn whole (exteriors); the colours are only read then
		RE::NiColor upper{};
		RE::NiColor horizon{};
		RE::NiColor cloud{};      ///< Cloud layers' mean colour
		float cloudCover = 0.0f;  ///< Share of the sky they cover, 0-1
		bool operator==(const SkyColors&) const = default;
	};

	/** @brief A scene light that lights the drops, as the game holds it. */
	struct RainLight
	{
		std::uintptr_t key = 0;  ///< Its NiLight's address; compared only, as the light may be gone
		RE::NiPoint3 position{};
		RE::NiColor diffuse{};
		float fade = 0.0f;
		float softening = 0.0f;  ///< Squared softening of its falloff, game units^2
		bool lane = false;       ///< Its values are the simulation step's, not the main thread's
		bool operator==(const RainLight&) const = default;
	};
	/** @brief Lights a capture takes: more than the list holds, so a held light stays known while others outrank it. */
	static constexpr std::uint32_t kMaxCandidateLights = 24;

	/** @brief The game's values the rain needs, captured on the game thread for the graph modes. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::RealRain;

		bool raining = false;  ///< A rain emitter draws; what follows is only filled then
		WeatherRain weather{};
		SkyColors sky{};
		float gameRate = 0.0f;        ///< Game seconds per real second; 0 while the game stands still
		RE::NiPoint3 windVelocity{};  ///< The emitter's wind, game units per game second
		RE::NiPoint3 velocity{};      ///< Its whole drift
		float cubeSize = 0.0f;        ///< Rain volume size, game units
		std::uint32_t lightCount = 0;
		std::array<RainLight, kMaxCandidateLights> lights{};
		bool operator==(const Block&) const = default;
	};

	/** @brief What one drawn frame's update takes, from the engine in the D3D11 mode and from the snapshot in the graph modes. */
	struct FrameInputs
	{
		bool raining = false;
		WeatherRain weather{};
		SkyColors sky{};
		bool wind = false;  ///< windAngle and windSpeed hold the sky's
		float windAngle = 0.0f;
		float windSpeed = 0.0f;
		float gameSeconds = 0.0f;  ///< Game time since the last drawn frame
		float realSeconds = 0.0f;
		RE::NiPoint3 eye{};      ///< World camera the frame draws with
		bool cameraCut = false;  ///< The camera doesn't continue the last frame's
		std::vector<RainLight> lights;
	};

	/** @brief Feature buffer. Mirrors RealRainSettings in SharedData.hlsli. Enable is cleared without a raindrop texture or blend state. */
	struct PerFrame
	{
		uint Enable;
		float MotionStretch;
		float MotionTransparency;
		float FallPhase;                     ///< Reference drop's total fall, wrapped over kFallSpeedSteps rain volumes
		float4 TextureBounds{ 0, 0, 1, 1 };  ///< UV rectangle of the raindrop texture's alpha coverage
		float2 TextureRadiusScale{ 1, 1 };   ///< Billboard half-extents per unit drop radius
		float RainVisibility;
		float ShellVisibility;
		float4 DropVelocity{};  ///< xy: engine wind drift, z: reference drop fall, game units per real second; w: 1 once measured
		float RainRate;         ///< mm/h, after weather scaling
		float ShellDensity;
		float Storminess;                        ///< 0 steady rain, 1 thunderstorm drop sizes; blends through weather transitions
		float CurtainChance;                     ///< Share of gust squares whose sheet is a curtain
		float4 Gust{};                           ///< xy: air drift with the wind, m; z: gust time, game s; w: gust strength
		float4 Wind{};                           ///< xy: direction the wind blows towards; z: speed, m/s; w: gust at the camera (1 = mean)
		float4 GustPush{};                       ///< xy: drop push so far, wrapped over the rain volume, game units; zw: its velocity, game units/s
		float4 WindSwing{};                      ///< xy: mean wind direction; z: storm swing amplitude, radians; w: unused
		float4 CameraVelocity{};                 ///< xy: eased horizontal camera velocity, game units per real second; zw: unused
		float4 MotionHistory{};                  ///< x: real s since the newest history sample; y: samples per real s; z: samples filled; w: unused
		float4 SkyUpper{};                       ///< rgb: weather's upper sky colour, working space; w: 1 when set (exteriors)
		float4 SkyHorizon{};                     ///< rgb: weather's horizon colour, working space; w: unused
		float4 CloudColor{};                     ///< rgb: vanilla cloud layers' mean colour, working space; w: their cover, 0-1
		uint LightCount = 0;                     ///< Lights in LightPosition and LightColor
		float CurtainStrength = 0.0f;            ///< Times the weather's rain a curtain's core holds
		float ShellOverlap = 3.0f;               ///< Streaks a near shell pixel tests per drop size; the far shell tests one fewer
		float RainContrast = 1.0f;               ///< Contrast between the ground and sky a near drop shows; 1 is physical
		float4 ShellClasses[3]{};                ///< Rain shells' drop size classes: x: fall speed scale; y: cross-section, m^2/m^3; z: drops per m^3; w: diameter span
		float4 ShellRain{};                      ///< x: drop size distribution slope, 1/mm; y: all shell classes' cross-section, m^2/m^3; zw: unused
		float4 LightPosition[kMaxRainLights]{};  ///< xyz: world position, game units; w: falloff softening, game units^2
		float4 LightColor[kMaxRainLights]{};     ///< rgb: colour, working space; w: fade
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	/** @brief A loaded raindrop texture, or the reason it failed to load. */
	struct RaindropTexture
	{
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		RealRainTexture::Footprint footprint;
		std::string status;  ///< Failure reason; empty when loaded
	};

	RaindropTexture defaultRaindrops;  ///< Bundled with the feature
	RaindropTexture presetRaindrops;   ///< enbraindrops.png from the Effects 11 preset

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	/** @brief Loads the bundled default raindrop texture. */
	virtual void SetupResources() override;
	virtual void PostPostLoad() override;
	/** @brief Graph modes: notes what the shells and curtains need for their next frame revision. */
	virtual void Prepass() override;
	/** @brief Fills Block from the game. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	/** @brief This frame's feature buffer; the [RAIN] values come from Effects 11 while IsManagedByENB(). */
	PerFrame GetCommonBufferData();
	/** @brief The last feature buffer GetCommonBufferData made. Render thread. */
	const PerFrame& GetFrame() const { return perFrameCache; }
	/** @brief Real seconds the last drawn frame's rain moved by; 0 while the game stands still. Render thread. */
	float GetFrameSeconds() const { return frameSeconds; }
	/** @brief The shells' drift table for this frame, valid until the next call. Render thread. */
	std::span<const float4> BuildDriftTable();
	/** @brief How many times the near rain volume is drawn for DropDensity at the rain rate, the engine's own included. */
	std::uint32_t GetDropCopies() const;
	/** @brief The refractive drops' alpha blending. Null if it failed to create. */
	ID3D11BlendState* GetBlendState() const { return alphaBlendState.get(); }
	/** @brief Why refractive rain cannot be drawn, for the menus: the rendering mode, or the bundled texture's failure. Empty when it can. */
	std::string UnavailableReason() const;
	/** @brief True while Effects 11 is active and owns the [RAIN] settings. */
	bool IsManagedByENB() const;
	/** @brief The preset's raindrop texture under Effects 11 if loaded, else the bundled one; null if neither loaded. */
	ID3D11ShaderResourceView* GetRaindropSRV() const;
	/** @brief Loads enbraindrops.png from the Effects 11 preset folder; called whenever a preset is applied. */
	void LoadPresetRaindrops(const std::filesystem::path& a_presetPath);

	/** @brief For rain passes: binds the vertex shader feature buffers and raindrop texture, and measures the rain's motion. */
	void ModifyParticle(RE::BSRenderPass* a_pass);
	/** @brief Switches refractive rain passes to alpha blending. */
	void ParticleShaderHacks();
	/** @brief Redraws the engine's rain volume enough times for DropDensity at the rain rate; the shader offsets each copy. */
	void DrawDropCopies();
	/**
	 * @brief Draws the drop sky table, the curtains and the shells right after the engine's rain, while its targets, depth
	 * and occlusion are bound.
	 */
	void DrawRainLayers();
	/**
	 * @brief Fills driftTableUpload from the motion history and a_data's drop and camera velocities. The shells read
	 * each drop's path and lean from it at the drop's fall time, one interpolated lookup instead of three history walks.
	 */
	void UpdateDriftTable(const PerFrame& a_data);
	/** @brief Creates the drift table if needed and uploads this frame's. False on a D3D failure, which skips the shells. */
	bool PrepareDriftTable();
	/** @brief After the engine's rain draw: restores the pixel slots ModifyParticle bound for it. */
	void RestoreParticleResources();
	virtual void ClearShaderCache() override;

private:
	/** @brief True for a rain pass drawn with our rain shaders while refractive rain is active. */
	bool IsRefractiveRainPass();
	/** @brief This frame's inputs read from the engine. D3D11 mode, as the frame is drawn. */
	FrameInputs EngineInputs();
	/** @brief This frame's inputs from the snapshot and the presentation clock; also steps the drops' fall. Graph modes. */
	FrameInputs SnapshotInputs();
	/** @brief The lights that light the drops most at a_eye, unsorted, and how many. a_capture: takes a frame snapshot's values. */
	static std::uint32_t CollectRainLights(const RE::NiPoint3& a_eye, bool a_capture, std::span<RainLight> a_out);
	/** @brief Fall speed of the reference drop, game units per second. Mirrors Raindrop::TerminalVelocity(ReferenceDiameter). */
	static float ReferenceFallSpeed()
	{
		static const float speed = (9.65f - 10.3f * std::exp(-0.6f * 0.92f)) / Util::Units::GAME_UNIT_TO_M;
		return speed;
	}
	/**
	 * @brief Sets the drops' velocity from the emitter's own, and advances their fall by a_gameSeconds.
	 * @param a_velocity Sideways drift, game units per game second.
	 */
	void SetDropVelocity(const RE::NiPoint3& a_velocity, float a_cubeSize, float a_gameSeconds);
	/**
	 * @brief The weather's wind direction and speed, swinging back and forth in storms.
	 * @param a_gustiness Gust strength, 0 to WindGusts; scales the storm swing.
	 */
	Wind GetWind(const FrameInputs& a_inputs, float a_gustiness) const;
	/**
	 * @brief Advances the air drift and gust clock one frame, and reads the gust at the camera: its rain multiplier and
	 * its sideways push on the drops.
	 * @param a_gustiness Gust strength, 0 to WindGusts.
	 */
	void UpdateGusts(const FrameInputs& a_inputs, const Wind& a_wind, float a_gustiness);
	/** @brief Measures the engine's rain drift since last frame, per real second, from the emitter's wind offset. */
	void MeasureDropVelocity(RE::BSRenderPass* a_pass);
	/** @brief Eases cameraVelocity towards the camera's horizontal motion since last frame, skipping teleports. */
	void MeasureCameraVelocity(const FrameInputs& a_inputs);
	/**
	 * @brief Fills the buffer's light list with the scene lights that light the drops most at the camera. Once a frame:
	 * lights fade in and out of the list over kLightFadeTime instead of popping, and a light in the list keeps its place
	 * until another outranks it by kLightHysteresis, so near-equal lights don't trade places every frame.
	 * Positions are stored in world space: the shaders subtract the camera they draw with, as the camera cached when this
	 * runs may be another one (reflections, the first-person arms).
	 */
	void SelectRainLights(PerFrame& a_data, const FrameInputs& a_inputs);
	/** @brief Fills the buffer's weather sky and vanilla cloud colours, the drops' background without Physical Sky. */
	static void SetSkyColors(PerFrame& a_data, const SkyColors& a_sky);
	/** @brief True when the world camera was recorded by this frame's or last frame's rain draw. */
	bool HasRecentRainCamera() const;
	/**
	 * @brief World camera position from the rain draw; the cached frame buffer's until the rain has drawn, or after a
	 * gap in the rain, when the recorded one is where the camera was before the gap.
	 */
	const float4& GetRainCameraPosition() const;
	/** @brief Integrates the drops' horizontal motion relative to the camera and records it in the motion history. */
	void UpdateMotionHistory(const FrameInputs& a_inputs);
	/**
	 * @brief Queues the shell and curtain shaders in the background the first time each is wanted, and takes the finished
	 * ones. Until a set has compiled it stays null and isn't drawn; a set that fails to compile stays null.
	 * @param a_shells The rain shells are on.
	 * @param a_curtains The rain curtains are on.
	 */
	void UpdateLayerShaders(bool a_shells, bool a_curtains);
	/**
	 * @brief Traces the curtains at quarter resolution and composites them over the scene; restores the state it changes.
	 * @param a_sceneDepth The depth the rain is tested against, readable (not bound as a depth target).
	 */
	void DrawRainCurtains(ID3D11ShaderResourceView* a_sceneDepth);

	/// Pixel slots the rain shaders read Physical Sky's sky and cloud textures from, each with the view it replaced. It
	/// binds them early in the frame, but later passes reuse the slots before the rain
	using RainResourceSlots = std::array<std::pair<UINT, winrt::com_ptr<ID3D11ShaderResourceView>>, 13>;
	/** @brief Binds the rain's Physical Sky resources, saving what each slot held into a_saved. */
	static void BindRainResources(RainResourceSlots& a_saved);
	/** @brief Puts back the views BindRainResources saved, and clears a_saved. */
	static void RestoreRainResources(RainResourceSlots& a_saved);
	RainResourceSlots particleResources{};  ///< Saved around the engine's rain draw
	bool particleResourcesBound = false;

	// Rain shells, all drawn by one cone. Mirrors RainLayers::Segments in Layers.hlsl
	static constexpr UINT kLayerSegments = 64;
	static constexpr UINT kLayerSceneDepthSlot = 4;  ///< Mirrors TexSceneDepth in Layers.hlsl
	static constexpr UINT kLayerHistorySlot = 6;     ///< Mirrors DriftTable in Layers.hlsl
	static constexpr UINT kZenithDepthSlot = 8;      ///< Mirrors TexZenithDepth in Layers.hlsl
	/// Element 0 is 0 (now), element k the drops' relative travel since sample k - 1; past the filled samples it repeats the oldest
	std::array<float2, kMotionHistorySize + 1> motionHistoryUpload{};
	/// The drops' travel relative to the camera since each table time (xy) and its rate averaged over kSlopeWindow
	/// (zw). Entry 0 is kSlopeWindow ahead of now; from entry 1, a window before the newest sample, entries are half a
	/// sample apart
	std::array<float4, kDriftTableSize> driftTableUpload{};
	std::unique_ptr<StructuredBuffer> driftTableBuffer;
	bool driftTableFailed = false;  ///< The last upload failed; its warning is logged once
	winrt::com_ptr<ID3D11VertexShader> layersVS;
	winrt::com_ptr<ID3D11PixelShader> layersPS;
	// Shell fields: what the shells take only from the view direction, at 1 / kShellFieldScale of render size. Mirrors
	// RainLayers::FieldScale and TexShellFields in Layers.hlsl, which lists the slices; read with curtainSampler
	static constexpr UINT kShellFieldScale = 4;
	static constexpr UINT kShellFieldSlot = 5;
	static constexpr UINT kShellFieldSlices = 4;
	winrt::com_ptr<ID3D11VertexShader> shellFieldsVS;
	winrt::com_ptr<ID3D11PixelShader> shellFieldsPS;
	std::unique_ptr<Texture2D> shellFieldTexture;
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, kShellFieldSlices> shellFieldTargets;  ///< One per slice
	/**
	 * @brief Draws the shell fields at a fraction of a_target's size, leaving the viewport as it found it. The caller
	 * restores the targets, shaders, blend state, a_sceneDepth's slot and the sampler slot.
	 * @param a_sceneDepth Depth the shells read, which tells the fields where the scene cuts the far shell short.
	 * @return False if the field texture couldn't be created, which skips the shells.
	 */
	bool DrawShellFields(ID3D11RenderTargetView* a_target, ID3D11ShaderResourceView* a_sceneDepth);
	winrt::com_ptr<ID3D11RasterizerState> layersRasterizerState;
	winrt::com_ptr<ID3D11DepthStencilState> layersDepthState;  ///< The rain's depth state, writes off
	D3D11_DEPTH_STENCIL_DESC layersDepthDesc{};                ///< Source of layersDepthState, to detect changes
	/// Compiles the shell and curtain shaders off the render thread: the curtain trace takes a minute or more on a cold cache
	Util::AsyncShaderSet layerShaders;
	bool shellShadersQueued = false;
	bool curtainShadersQueued = false;
	bool skyTableShadersQueued = false;
	bool layerShadersChecked = true;                    ///< The last queued compiles have been named or reported as failed
	std::atomic_bool layerRecompileRequested{ false };  ///< Set by ClearShaderCache, which the file watcher calls off the render thread

	// Drop sky table: a sub-pixel drop's light for every view direction, drawn once a frame for the shells and curtains.
	// Mirrors Raindrop::SkyTableSize in DropLight.hlsli and TexDropSkyLight in Layers.hlsl and Curtains.hlsl
	static constexpr UINT kSkyTableWidth = 64;
	static constexpr UINT kSkyTableHeight = 32;
	static constexpr UINT kSkyTableSlot = 7;
	winrt::com_ptr<ID3D11VertexShader> skyTableVS;
	winrt::com_ptr<ID3D11PixelShader> skyTablePS;
	std::unique_ptr<Texture2D> skyTableTexture;  ///< Created by SetupResources; null if that failed, which disables the shells and curtains
	/** @brief Draws the drop sky table with the rain's sky resources bound, and binds it for the shells and curtains. */
	void DrawDropSkyTable();

	// Rain curtains. Mirrors RainCurtains::Scale and the registers in Curtains.hlsl
	static constexpr UINT kCurtainScale = 4;
	static constexpr UINT kCurtainTextureSlot = 5;
	static constexpr UINT kCurtainSamplerSlot = 4;
	winrt::com_ptr<ID3D11VertexShader> curtainsVS;
	winrt::com_ptr<ID3D11PixelShader> curtainsTracePS;
	winrt::com_ptr<ID3D11PixelShader> curtainsCompositePS;
	winrt::com_ptr<ID3D11SamplerState> curtainSampler;  ///< Linear clamp, for the curtains and the shell fields
	/// Traced curtains (coverage, coverage * distance) at 1 / kCurtainScale of render size. Ping-ponged: each frame traces
	/// into one, blending in the other as history
	std::array<std::unique_ptr<Texture2D>, 2> curtainTextures;
	uint32_t curtainCurrent = 0;
	bool curtainHistoryValid = false;  ///< The other texture holds a trace
	uint32_t curtainHistoryFrame = 0;  ///< Frame that trace was made, so only the next frame reuses it
	Util::FrameChecker layersChecker;

	// Drop copies. The engine's volume holds ~1000 drops in 18.5 m, far fewer than heavy rain; each copy adds the volume
	// again
	static constexpr UINT kDropCopySlot = 7;      ///< Vertex constant buffer slot. Mirrors RainCopy in Particle.hlsl
	winrt::com_ptr<ID3D11Buffer> dropCopyBuffer;  ///< Copy flag; bound only for the copy draw, so the engine's draw reads 0
	Util::FrameChecker dropCopiesChecker;

	winrt::com_ptr<ID3D11BlendState> alphaBlendState;

	// Cached: the feature buffer is rebuilt several times per frame and the particle hooks run per pass
	PerFrame perFrameCache{};
	WeatherRain weatherRain{};  ///< The weather behind perFrameCache, for the debug section
	Util::FrameChecker perFrameCacheChecker;

	// Rain motion, measured from the emitter and used by the next frame's buffer
	RE::NiPoint3 lastDriftOffset{};
	float4 dropVelocity{};
	double fallPhase = 0.0;
	bool hasLastDriftOffset = false;
	uint32_t lastDriftFrame = 0;  ///< Frame lastDriftOffset was read, so velocity is only measured between consecutive draws
	double gustDrift[2]{};        ///< Air drift with the wind, m; carries the gusts
	double gustTime = 0.0;        ///< Gust clock, game s; also drives the storm swing
	float cameraGust = 1.0f;      ///< Gust at the camera, 1 = mean
	float2 gustPushVelocity{};    ///< Sideways push on the drops, game units/s
	float pushedSheets = 0.0f;    ///< Sheet over the camera, eased over kGustPushResponse
	double gustPush[2]{};         ///< Push so far, wrapped over the rain volume, game units
	float rainCubeSize = 0.0f;    ///< Rain volume size, game units; 0 until measured
	Util::FrameChecker dropVelocityChecker;
	double lastGameTime = -1.0;         ///< Presented game time of the last drawn frame; negative before the first
	float frameSeconds = 0.0f;          ///< Real seconds the last drawn frame moved by
	float gameRate = 1.0f;              ///< Game seconds per real second while the game last ran
	RE::NiPoint3 lastCameraPosition{};  ///< Camera position the shaders saw last frame
	float2 cameraVelocity{};            ///< Horizontal camera velocity eased over kCameraVelocityResponse, game units per real second
	bool hasLastCameraPosition = false;
	bool lastCameraFromRain = false;  ///< lastCameraPosition came from the rain draw rather than the cached frame buffer
	float4 rainCameraPosition{};      ///< World camera position recorded during the rain draw
	uint32_t rainCameraFrame = 0;     ///< Frame rainCameraPosition was recorded

	/// A light in the rain's list, kept across frames so it can fade in and out
	struct RainLightSlot
	{
		std::uintptr_t key = 0;  ///< Identifies the light (RainLight::key)
		float weight = 0.0f;     ///< How far it has faded in, 0-1
		float4 position{};       ///< Last seen, so a light that disappears fades out where it was
		float4 color{};          ///< Last seen
	};
	std::array<RainLightSlot, kMaxRainLights> rainLights{};
	uint rainLightCount = 0;
	float2 cameraStep{};  ///< Camera displacement this frame, game units; 0 on a teleport
	bool motionHistoryReset = true;
	double motionTravel[2]{};                                               ///< Drops' horizontal travel relative to the camera so far, game units
	std::array<std::array<double, 2>, kMotionHistorySize> motionHistory{};  ///< motionTravel at each sample, ring
	UINT motionHistoryHead = 0;
	UINT motionHistoryCount = 0;
	float motionHistoryAge = 0.0f;  ///< Real s since the newest sample
	bool hasRainCameraPosition = false;
};
