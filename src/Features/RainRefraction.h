#pragma once

#include "RainRefraction/TextureFootprint.h"

#include <winrt/base.h>

/**
 * @brief Renders rain as refractive drops that reflect and refract the Dynamic Cubemaps environment.
 * While Effects 11 is active its preset owns the settings and supplies the raindrop texture.
 */
struct RainRefraction : Feature
{
public:
	virtual bool IsCore() const override { return true; }

	virtual inline std::string GetName() override { return "Rain Refraction"; }
	virtual std::string GetDisplayName() override { return T("feature.rain_refraction.name", "Rain Refraction"); }
	virtual inline std::string GetShortName() override { return "RainRefraction"; }
	virtual inline std::string_view GetShaderDefineName() override { return "RAIN_REFRACTION"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	virtual bool HasShaderDefine(RE::BSShader::Type a_type) override { return a_type == RE::BSShader::Type::Particle; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.rain_refraction.description", "Renders rain as refractive drops that reflect and refract the surrounding environment."),
			{ T("feature.rain_refraction.key_feature_1", "Raindrop normal map with Fresnel reflection and refraction from Dynamic Cubemaps"),
				T("feature.rain_refraction.key_feature_2", "Adjustable motion stretch and transparency"),
				T("feature.rain_refraction.key_feature_3", "Driven by the Effects 11 preset and its enbraindrops.png while Effects 11 is active") } };
	}

	static constexpr float kMinMotionStretch = 0.01f;
	static constexpr float kMaxMotionStretch = 3.0f;
	/** @brief Drops fall at multiples of 1 / kFallSpeedSteps of the rain's speed. Mirrors Raindrop::SpeedSteps in Particle.hlsl. */
	static constexpr int kFallSpeedSteps = 8;

	static constexpr float kMinVisibility = 1.0f;
	/** @brief Past this the shells' streaks crowd into a flat grey sheet. */
	static constexpr float kMaxShellVisibility = 6.0f;
	/** @brief Daylight needs several times night's opacity for drops to show against a lit backdrop. */
	static constexpr float kMaxRainVisibility = 256.0f;
	/** @brief Sun heights (sine of its elevation) over which visibility blends from the night value to the day value: about -6 to +6 degrees. */
	static constexpr float kNightSunHeight = -0.1f;
	static constexpr float kDaySunHeight = 0.1f;
	static constexpr int kMaxDropDensity = 16;
	static constexpr float kMinShellDensity = 0.05f;
	static constexpr float kMaxShellDensity = 1.0f;
	static constexpr float kMinRainRate = 0.5f;
	static constexpr float kMaxRainRate = 100.0f;
	/** @brief Rain rate in mm/h at which DropDensity copies are drawn: heavy rain. */
	static constexpr float kReferenceRainRate = 25.0f;
	/** @brief Highest precipitation density read from a weather's particle record; vanilla uses 1 for rain and 2 for storms. */
	static constexpr float kMaxWeatherDensity = 10.0f;
	static constexpr float kMaxWindGusts = 2.0f;
	/** @brief Share of the gust field's squares whose sheet is a curtain at a Curtain Amount of 1. */
	static constexpr float kCurtainChance = 0.25f;
	static constexpr float kMinCurtainAmount = 0.25f;
	/** @brief kCurtainChance times this reaches the gust field's own chance, Raindrop::GustChance: every sheet a curtain. */
	static constexpr float kMaxCurtainAmount = 2.6f;
	/** @brief Weather wind speeds, as the 0-1 share of the record's byte, over which gusts grow from none to full: vanilla overcast rain sits near the start, storms near the end. */
	static constexpr float kCalmWind = 0.08f;
	static constexpr float kGustyWind = 0.23f;
	/** @brief Wind speed in m/s per unit of the weather's 0-1 wind: vanilla overcast rain blows at about 6 m/s, storms 12. */
	static constexpr float kWindSpeedScale = 60.0f;
	/** @brief Furthest a full-strength storm swings the wind from the weather's direction, in radians (50 degrees). */
	static constexpr float kStormVeer = 0.87f;
	/** @brief Extra speed in m/s a full-strength gust drives the drops sideways at, in the middle of a newly formed sheet: about a 20 degree lean on heavy drops. */
	static constexpr float kGustPushSpeed = 4.0f;
	/** @brief Seconds the drops take to pick up or lose a gust's push: they are carried by the air, so they lean in and out of it rather than snapping with the sheet's edge. */
	static constexpr float kGustPushResponse = 1.5f;
	// Seconds over which the shells' slant follows the camera's speed, so starting and stopping swing it rather than jump it
	static constexpr float kCameraVelocityResponse = 0.25f;
	// m/s: a camera step faster than this is a teleport (fast travel, coc, a cut), which the rain does not count as motion
	static constexpr float kMaxCameraSpeed = 50.0f;
	/**
	 * @brief Share of the wind's speed the rain drifts sideways at. Rain moves with the air, but the wind near the ground,
	 * where the drops are seen, is slower than the weather's; where the engine's own drift falls short of this, the drops
	 * are pushed the rest of the way, so the rain slants with the wind the sheets sweep at.
	 */
	static constexpr float kWindDriftShare = 0.6f;

	/**
	 * @brief User settings. Enable, MotionStretch and MotionTransparency mirror the Effects 11 preset's [RAIN] keys, which
	 * replace them while Effects 11 is active; the rest have no preset counterpart and apply in both modes. Scene settings
	 * can override any of them per weather, so storms and drizzle each get their own rain.
	 */
	struct Settings
	{
		bool Enable = false;
		float MotionStretch = 1.0f;
		float MotionTransparency = 0.0f;
		bool Layers = true;                ///< Draw the rain shells that fill in the drops the engine's rain volume lacks
		bool Gusts = false;                ///< Gusts gather the rain into sheets that burst over the camera and sweep across the land; costs GPU time in the shells
		bool Curtains = false;             ///< With Gusts on, draw the curtains of rain the gusts sweep across the land beyond the shells; GPU intensive
		float RainRate = 12.5f;            ///< mm/h at a weather precipitation density of 1; the weather's density scales it
		float RainVisibilityDay = 64.0f;   ///< Opacity gain on each near drop with the sun up; 1 is a drop's physical share of the pixels it crosses
		float RainVisibilityNight = 9.0f;  ///< Opacity gain with the sun down, where a dark backdrop lets fainter drops show
		int DropDensity = 8;               ///< Copies of the engine's rain volume drawn at kReferenceRainRate, the engine's own included
		float ShellVisibility = 4.5f;      ///< Daylight opacity gain on each streak in the rain shells; 1 is physical. Dims at night by the drops' night/day ratio, down to 1
		float ShellDensity = 0.35f;        ///< Share of real rain's drop count the rain shells draw
		float WindGusts = 1.0f;            ///< Strength of the gusts that gather the rain into sheets; the weather's wind scales it
		float CurtainAmount = 1.0f;        ///< How many of the gusts' sheets show as curtains, relative to the default
	} settings;

	/** @brief What a weather gives the rain. */
	/**
	 * @brief The wind the rain moves with. GetWind() is the one place the rain reads it, so a wind feature can supply its
	 * own by replacing that function's body.
	 */
	struct Wind
	{
		float2 direction{ 1.0f, 0.0f };  ///< Unit vector the wind blows towards, in world xy
		float speed = 0.0f;              ///< m/s
		float2 mean{ 1.0f, 0.0f };       ///< Unit vector of the mean direction a storm swings the wind about; sheets formed earlier keep the heading they formed in
		float veer = 0.0f;               ///< Amplitude of the storm's swing in radians: direction is mean turned by veer * StormSwing(gust time)
	};

	/**
	 * @brief Where a storm's wind is in its swing about its mean direction at a gust time, -1 to 1: two incommensurate
	 * periods of 10-25 s so the swings never repeat. Mirrors Raindrop::StormSwing.
	 */
	static float StormSwing(float a_time)
	{
		return 0.6f * std::sin(a_time * 0.27f) + 0.4f * std::sin(a_time * 0.63f + 1.3f);
	}

	struct WeatherRain
	{
		float density = 0.0f;  ///< Precipitation density of its particle record; 0 without rain
		float storm = 0.0f;    ///< 1 with thunder and lightning
		float wind = 0.0f;     ///< Wind speed as a 0-1 share
	};

	/** @brief Feature buffer data, matching RainRefractionSettings in SharedData.hlsli; Enable is cleared when the raindrop texture or blend state is missing. */
	struct PerFrame
	{
		uint Enable;
		float MotionStretch;
		float MotionTransparency;
		float FallPhase;                     ///< The reference drop's fall at its terminal velocity, wrapped over kFallSpeedSteps cubes
		float4 TextureBounds{ 0, 0, 1, 1 };  ///< UV rectangle of the raindrop texture's alpha coverage
		float2 TextureRadiusScale{ 1, 1 };   ///< Billboard half-extents per unit drop radius
		float RainVisibility;                ///< RainVisibilityDay and RainVisibilityNight blended by the sun's height
		float ShellVisibility;
		float4 DropVelocity{};  ///< xy: the engine's wind drift, z: the reference drop's terminal fall, in world units per real second; w: 1 once measured
		float RainRate;         ///< mm/h: the setting scaled by the weather's precipitation density
		float ShellDensity;
		float Storminess;  ///< 0 for steady rain, 1 for a thunderstorm's drop sizes; blended through weather transitions
		float CurtainChance;  ///< Share of the gust field's squares whose sheet is a curtain
		float4 Gust{};       ///< xy: the air's drift with the wind in m, which carries the gusts; z: gust time in game seconds; w: gust strength
		float4 Wind{};       ///< xy: the direction the wind blows towards; z: its speed in m/s; w: the gust at the camera, 1 being the rain's mean
		float4 GustPush{};   ///< xy: the gusts' push on the drops so far, wrapped over the rain volume, in world units; zw: its velocity in world units per second
		float4 WindSwing{};  ///< xy: the wind's mean direction, which a storm swings about; z: the swing's amplitude in radians; w: unused
		float4 CameraVelocity{};  ///< xy: the camera's horizontal velocity, eased over kCameraVelocityResponse, in world units per real second; zw: unused
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	/** @brief A loaded raindrop texture, or the reason it failed to load. */
	struct RaindropTexture
	{
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		RainRefractionTexture::Footprint footprint;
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

	/** @brief Shader data for the current frame, taken from the Effects 11 preset while IsManagedByENB(). */
	PerFrame GetCommonBufferData();
	/** @brief Returns true while Effects 11 is active, which then owns the rain settings. */
	bool IsManagedByENB() const;
	/** @brief The preset's raindrop texture while managed by ENB and it loaded, otherwise the bundled default; null if neither loaded. */
	ID3D11ShaderResourceView* GetRaindropSRV() const;
	/** @brief Loads enbraindrops.png from the Effects 11 preset folder; called whenever a preset is applied. */
	void LoadPresetRaindrops(const std::filesystem::path& a_presetPath);

	/** @brief Binds the vertex shader feature buffers for rain passes, plus the raindrop texture while refraction is active, and measures the rain's motion. */
	void ModifyParticle(RE::BSRenderPass* a_pass);
	/** @brief Switches refractive rain passes to alpha blending. */
	void ParticleShaderHacks();
	/** @brief Redraws the engine's rain volume right after its own draw until the drop count matches DropDensity at the rain rate, each copy shifted by its own offset in the shader. */
	void DrawDropCopies();
	/** @brief Draws the rain curtains and the rain shells right after the engine's rain draw, while its targets, depth and precipitation occlusion are still bound. */
	void DrawRainLayers();
	virtual void ClearShaderCache() override;

private:
	/** @brief Returns true when the current particle pass is rain and refractive rain is active this frame. */
	bool IsRefractiveRainPass();
	/** @brief The current weather's rain, blended with the previous weather's while it transitions. */
	WeatherRain GetWeatherRain() const;
	/**
	 * @brief The wind the rain moves with: the weather's direction and speed, swung back and forth in storms, whose wind
	 * shifts within seconds. The gusts follow it.
	 * @param a_gustiness Gust strength, 0 to WindGusts, which scales how far storms swing the wind.
	 */
	Wind GetWind(float a_gustiness) const;
	/**
	 * @brief Advances the air's drift with the wind and the gust clock by one frame, and reads the gust at the camera:
	 * how much the sheet over it gathers the rain, and how hard it drives the drops sideways.
	 * @param a_gustiness Gust strength, 0 to WindGusts.
	 */
	void UpdateGusts(const Wind& a_wind, float a_gustiness);
	/** @brief Blends the day and night rain visibility by the sun's height, geometrically so the gain eases evenly through twilight. */
	float GetRainVisibility() const;
	/** @brief Measures how far the engine moved the rain volume since the previous frame, per real second, from the emitter's offset. */
	void MeasureDropVelocity(RE::BSRenderPass* a_pass);
	/** @brief Eases cameraVelocity towards the camera's horizontal motion since last frame, skipping teleports. */
	void MeasureCameraVelocity();
	/** @brief Compiles the rain shell and curtain shaders on first use; each set stays null if compilation failed, which skips what it draws. */
	void EnsureLayerShaders();
	/**
	 * @brief Traces the rain curtains at a quarter of the resolution and composites them over the scene, restoring every
	 * state it changes.
	 * @param a_sceneDepth The depth the rain is tested against, not bound as a depth target.
	 */
	void DrawRainCurtains(ID3D11ShaderResourceView* a_sceneDepth);

	// Rain shells. Mirrors RainLayers::ShellCount and RainLayers::Segments in RainRefraction/Layers.hlsl.
	static constexpr UINT kLayerShellCount = 2;
	static constexpr UINT kLayerSegments = 64;
	static constexpr UINT kLayerSceneDepthSlot = 4;  ///< Mirrors TexSceneDepth in RainRefraction/Layers.hlsl
	winrt::com_ptr<ID3D11VertexShader> layersVS;
	winrt::com_ptr<ID3D11PixelShader> layersPS;
	winrt::com_ptr<ID3D11RasterizerState> layersRasterizerState;
	winrt::com_ptr<ID3D11DepthStencilState> layersDepthState;  ///< The rain's depth state with depth writes off
	D3D11_DEPTH_STENCIL_DESC layersDepthDesc{};                ///< What layersDepthState was made from
	bool layerShadersRequested = false;

	// Rain curtains. Mirrors RainCurtains::Scale and the registers in RainRefraction/Curtains.hlsl.
	static constexpr UINT kCurtainScale = 4;
	static constexpr UINT kCurtainTextureSlot = 5;
	static constexpr UINT kCurtainSamplerSlot = 4;
	winrt::com_ptr<ID3D11VertexShader> curtainsVS;
	winrt::com_ptr<ID3D11PixelShader> curtainsTracePS;
	winrt::com_ptr<ID3D11PixelShader> curtainsCompositePS;
	winrt::com_ptr<ID3D11SamplerState> curtainSampler;
	/// The traced curtains, coverage and coverage-weighted distance, at a kCurtainScale-th of the render size. Each frame traces into one, blending in
	/// the other (last frame's), then they swap
	std::array<std::unique_ptr<Texture2D>, 2> curtainTextures;
	uint32_t curtainCurrent = 0;
	bool curtainHistoryValid = false;  ///< Last frame traced the curtains into the other texture, so it holds their history
	Util::FrameChecker layersChecker;

	// Drop copies. The engine's volume holds about 1000 drops in 18.5 m, thousands of times fewer than heavy rain has;
	// each copy adds the volume again. Mirrors RainCopy in Particle.hlsl.
	static constexpr UINT kDropCopySlot = 7;
	winrt::com_ptr<ID3D11Buffer> dropCopyBuffer;  ///< Holds the copy flag; bound only during the copy draw, so the engine's draw reads 0
	Util::FrameChecker dropCopiesChecker;

	winrt::com_ptr<ID3D11BlendState> alphaBlendState;

	// The feature buffer is rebuilt several times per frame and the particle hooks run per pass
	PerFrame perFrameCache{};
	Util::FrameChecker perFrameCacheChecker;

	// Rain motion: the emitter's offset last frame, and the smoothed velocity it gives; used by the next frame's buffer
	RE::NiPoint3 lastDriftOffset{};
	float4 dropVelocity{};
	double fallPhase = 0.0;
	bool hasLastDriftOffset = false;
	double gustDrift[2]{};      ///< The air's drift with the wind in m, which carries the gusts
	double gustTime = 0.0;      ///< Game seconds over which gusts form and fade, and the storm wind swings
	float cameraGust = 1.0;     ///< The gust at the camera, 1 being the rain's mean
	float2 gustPushVelocity{};  ///< The gust's push on the drops, in world units per second
	float pushedSheets = 0.0f;  ///< The sheet over the camera as the drops feel it, eased over kGustPushResponse
	double gustPush[2]{};       ///< The push so far, wrapped over the rain volume, in world units
	float rainCubeSize = 0.0f;  ///< The rain volume's size, in world units, once measured
	Util::FrameChecker dropVelocityChecker;
	float4 lastCameraPosition{};  ///< The camera position the shaders saw last frame
	float2 cameraVelocity{};  ///< The camera's horizontal velocity, eased over kCameraVelocityResponse, in world units per real second
	bool hasLastCameraPosition = false;
};
