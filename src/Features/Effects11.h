#pragma once

#include "Buffer.h"
#include "Effects11/SceneHandoff.h"
#include "Effects11/SettingManager.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

#include <array>
#include <cstdint>
#include <memory>
#include <source_location>
#include <winrt/base.h>

// C4324: the aligned PerFrame cache member pads the struct
#pragma warning(push)
#pragma warning(disable: 4324)

struct Effects11 : Feature
{
public:
	Effects11();

	virtual inline std::string GetName() override { return "Effects11"; }
	virtual inline std::string GetShortName() override { return "Effects11"; }
	virtual inline std::string GetDisplayName() override { return "Effects 11"; }
	virtual std::string_view GetCategory() const override { return "Post-Processing"; }
	virtual inline std::string_view GetShaderDefineName() override { return "EFFECTS11"; }
	bool HasShaderDefine(RE::BSShader::Type) override;

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.effects11.description", "Effects 11 loads ENBSeries-compatible FX post-processing. Install multiple presets under Data/SKSE/Plugins/CommunityShaders/Effects11/Presets/<Name>/ (each with enbseries.ini + enbseries/), use a classic root/Data enbseries install as Legacy, or ship effects11/ inside a unified Presets pack. Hotswap does not modify root files."),
			{ T("feature.effects11.key_feature_1", "ENBSeries-compatible FX support"),
				T("feature.effects11.key_feature_2", "Multi-preset library with in-game hotswap"),
				T("feature.effects11.key_feature_3", "Legacy root/Data enbseries support"),
				T("feature.effects11.key_feature_4", "Advanced post-processing pipeline"),
				T("feature.effects11.key_feature_5", "Dynamic UI variable system") }
		};
	}

	/** @brief The active preset belongs to the active preset pack, so nothing goes in the user config. */
	virtual bool UsesMainSettings() const override { return false; }

	struct alignas(16) PerFrame
	{
		uint Enable;
		float ColorPow;
		float LightSpriteIntensity;
		float FireIntensity;

		float FireCurve;
		float pad0[3];

		float CloudsCurve;
		float CloudsDesaturation;
		float CloudsEdgeIntensity;
		float CloudsEdgeMoonMultiplier;

		uint EnableProceduralSun;
		float ProceduralSunDiskCos;
		float ProceduralSunDiskRadiance;
		float ProceduralSunEdgeSoftness;

		float ProceduralSunHaloCos;
		float ProceduralSunHaloIntensity;
		uint UseProceduralGradientWeights;
		float ProceduralGradientWeightCurve;

		float LightSpriteCurve;
		float ProceduralSunHaloFalloff;
		float ProceduralSunRadianceLimit;
		float pad1;

		float ParticleIntensity;
		float ParticleLightingInfluence;
		float ParticleAmbientInfluence;
		float ParticlePointLightingInfluence;

		uint EnableVolumetricRays;
		float VolumetricRaysIntensity;
		float VolumetricRaysDensity;
		float VolumetricRaysSkyColorAmount;

		float VolumetricRaysDesaturation;
		float3 VolumetricRaysColorFilter;

		uint EnableCloudsScattering;
		float SkyScatteringIntensity;
		float SkyScatteringShadowAmount;
		float SkyScatteringAmount;

		float3 SkyScatteringColor;
		float SkyScatteringDustDarkening;

		float3 SkyScatteringDustTint;
		float SkyScatteringDustVolume;

		float3 SkyScatteringSunDirection;
		float SkyScatteringSunVisibility;

		float SkyScatteringHorizonRange;
		float SkyScatteringAtmosphereThickness;
		float SkyScatteringAirGlowIntensity;
		float SkyScatteringAirGlowRange;

		float SkyScatteringSunGlowIntensity;
		float SkyScatteringSunGlowRange;
		float SkyScatteringMoonGlowAmount;
		float SkyScatteringMoonGlowRange;

		float SkyScatteringSunIntensity;
		float CloudsLightingSunIntensity;
		float CloudsLightingMoonIntensity;
		uint EnableCloudsLightingFromMoon;

		uint CalculateCloudsEdgeFromScattering;
		float CloudsLightingDesaturation;
		float CloudsLightingForwardScattering;
		float CloudsLightingDensity;

		float3 CloudsColorFilter;
		float CloudsIntensity;

		float CloudsVertexAlphaBoost;
		float CloudsEdgeClamp;
		float CloudsEdgeFadePower;
		float SunBillboardTan;

		float MasserBillboardTan;
		float SecundaBillboardTan;
		float SkyScaleMultiplier = 1.0f;
		float SkyScatteringPad0;

		uint EnableWater;
		float WaterWavesAmplitude;
		float WaterMuddiness;
		float WaterSunLightingMultiplier;

		float WaterSunSpecularMultiplier;
		float WaterFresnelMin;
		float WaterFresnelMax;
		float WaterFresnelMultiplier;

		float WaterReflectionAmount;
		float WaterPad0;
		float WaterPad1;
		float WaterPad2;

		float StarsCurve;
		float StarsIntensity;
		float MoonCurve;
		uint EnableAnimatedStars;

		float StarsAnimationTime;
		float StarsAnimationDensity;
		float StarsAnimationIntensity;
		float AuroraIntensity;

		float AuroraCurve;
		uint FixBlackCrush;
		float2 NightSkyPad0;

		float3 VolumetricFogColorFilter;
		float VolumetricFogIntensity;

		float VolumetricFogCurve;
		float VolumetricFogOpacity;
		float VolumetricFogShadowAmount;
		uint VolumetricFogEnableLighting;

		float3 VolumetricRaysSkyColor;  ///< The weather's horizon colour
		uint VolumetricFogEnableShadows;

		uint VolumetricRaysSampleCount;
		uint GameVolumetricRaysDisableDithering;
		float2 GameVolumetricRaysPad0;

		float3 GameVolumetricRaysLightScale;  ///< Ungraded over graded sunlight, so game VL stays lit by the weather's own sunlight
		float GameVolumetricRaysCustomContribution;

		float3 GameVolumetricRaysCustomColor;
		float GameVolumetricRaysPad1;
	};
	static_assert(sizeof(PerFrame) % 16 == 0);
	static_assert(offsetof(PerFrame, VolumetricFogColorFilter) % 16 == 0);
	static_assert(offsetof(PerFrame, VolumetricRaysSkyColor) % 16 == 0);
	static_assert(offsetof(PerFrame, VolumetricRaysSampleCount) % 16 == 0);
	static_assert(offsetof(PerFrame, GameVolumetricRaysLightScale) % 16 == 0);
	static_assert(offsetof(PerFrame, GameVolumetricRaysCustomColor) % 16 == 0);
	static_assert(offsetof(PerFrame, EnableCloudsScattering) % 16 == 0);
	static_assert(offsetof(PerFrame, SkyScatteringColor) % 16 == 0);
	static_assert(offsetof(PerFrame, SkyScatteringDustTint) % 16 == 0);
	static_assert(offsetof(PerFrame, SkyScatteringSunDirection) % 16 == 0);
	static_assert(offsetof(PerFrame, SkyScatteringSunIntensity) % 16 == 0);
	static_assert(offsetof(PerFrame, CloudsColorFilter) % 16 == 0);
	static_assert(offsetof(PerFrame, MasserBillboardTan) % 16 == 0);
	static_assert(offsetof(PerFrame, StarsCurve) % 16 == 0);
	static_assert(offsetof(PerFrame, AuroraCurve) % 16 == 0);

	bool enableEffect = false;

	/** @brief Whether the active preset hands this feature back to CS through its manifest sceneControl. */
	bool IsHandedOff(E11Handoff::Feature feature) const { return handedOff[static_cast<size_t>(feature)]; }
	/** @brief Sets the runtime handoff flag; UnifiedPresetCatalog owns persisting it to the manifest. */
	void SetHandedOff(E11Handoff::Feature feature, bool value) { handedOff[static_cast<size_t>(feature)] = value; }
	/** @brief Whether Effects 11 drives a feature it can hand to CS. */
	bool OwnsFeature(E11Handoff::Feature feature) const { return loaded && enableEffect && !IsHandedOff(feature); }

	ID3D11PixelShader* raymarchVolumetricRaysPS = nullptr;
	ID3D11PixelShader* applyVolumetricRaysPS = nullptr;
	ID3D11ComputeShader* blurHCS = nullptr;
	ID3D11ComputeShader* blurVCS = nullptr;
	winrt::com_ptr<ID3D11BlendState> additiveBlendState;

	std::unique_ptr<Texture2D> vlTexA;
	std::unique_ptr<Texture2D> vlTexB;
	std::unique_ptr<Texture2D> vlDepthHalf;
	std::unique_ptr<ConstantBuffer> vlBlurCB;

	ID3D11PixelShader* sunRaysMaskPS = nullptr;
	ID3D11PixelShader* sunRaysBlurPS = nullptr;
	ID3D11PixelShader* sunRaysCompositePS = nullptr;
	std::unique_ptr<Texture2D> sunRaysTexA;
	std::unique_ptr<Texture2D> sunRaysTexB;
	std::unique_ptr<ConstantBuffer> sunRaysCB;

	/** @brief Sun color after the preset's sun desaturation and filter, normalized to a peak of 1; tints the sky scattering. */
	float3 scatteringSunColor = { 1.0f, 1.0f, 1.0f };
	/** @brief Sun direction used for sky scattering; mirrored below the horizon while the sun disc is hidden. */
	float3 scatteringSunDirection = { 0.0f, 0.0f, 1.0f };
	/** @brief Angular radius of the [PROCEDURALSUN] disc, in radians; the adaptation sun mask covers it. */
	float proceduralSunAngularRadius = 0.0f;
	/** @brief Per-channel sunlight before over after the [ENVIRONMENT] direct lighting grade, from the last OverrideWeather. */
	float3 directLightingUngradeScale = { 1.0f, 1.0f, 1.0f };

	/**
	* @brief What the render graph's declarations follow (frame revision plan, 6.10 and 6.11). Not saved.
	* The writers below raise them: Effects11's SettingManager, its effects' UI variables, reloads and shader cache clears.
	*/
	static constexpr std::uint32_t kVolumetricRaysBit = 1u;
	static constexpr std::uint32_t kSunRaysBit = 2u;
	static constexpr std::uint32_t kMoonRaysBit = 4u;
	CS::Setting<std::uint32_t> raysToggles = 0;        // EnableVolumetricRays, EnableSunRays and EnableMoonRays, a bit each
	CS::Setting<std::uint32_t> shaderCacheClears = 0;  // ClearShaderCache calls: the rays' programs are built again
	CS::Setting<std::uint32_t> fxShapeWrites = 0;      // writes to what the ORG FX runtime plans its chain from

	/**
	* @brief Any thread, with SettingManager's lock released. A setting, a UI variable or the effects changed, so the FX chain's
	* shape and the rays' toggles may have. Raises fxShapeWrites and sets raysToggles.
	*/
	void NoteShapeWrite();

	PerFrame GetCommonBufferData();
	/** @brief Fills the [SKYSCATTERING] and cloud lighting fields of the per-frame buffer. */
	void UpdateSkyScattering(PerFrame& a_data);

	virtual void DrawSettings() override;
	virtual void Load() override;
	/** @brief Registers the capture. */
	virtual void PostPostLoad() override;

	/** @brief What the effects read of the game, captured once per game update. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::Effects11;

		// The sky.
		bool hasSky = false;
		std::uint32_t skyMode = 0;  // RE::Sky::Mode
		bool skyHidden = false;     // kHideSky
		float weatherPct = 0.0f;
		float gameHour = 12.0f;
		std::uint32_t currentWeather = 0;  // local form ids after Location Weather: what UpdateCommonData feeds the effects
		std::uint32_t previousWeather = 0;
		float3 horizonColor{ 0, 0, 0 };

		// The sun: present at all, its nodes in place, its disc's visibility and blend, and where it is.
		bool hasSun = false;
		bool sunPlaced = false;          // the sun's and the sky's roots exist
		float sunVisibility = 0.0f;      // Util::GetSunVisibility
		bool sunBlendValid = false;      // the disc has a sky shader property
		float4 sunBlend{ 0, 0, 0, 0 };   // its blend colour, alpha in w
		float3 sunDirection{ 0, 0, 0 };  // Sky Sync's celestial direction
		float3 sunOffset{ 0, 0, 0 };     // the sun root's offset from the sky root

		// The moon Sky Sync lights from (its Caster value; Zenith for none), its light colour and direction.
		std::uint32_t moonCaster = 0;
		float4 moonColor{ 0, 0, 0, 0 };
		float3 moonDirection{ 0, 0, 0 };

		// The sky bodies' billboard half-angle tangents from the sky root; the sun falls back to the vanilla billboard's.
		float sunBillboardTan = 425.0f / 400.0f;
		float masserBillboardTan = 0.0f;
		float secundaBillboardTan = 0.0f;

		float worldFOV = 0.0f;  // the drawn world FOV in degrees, fovOffset included (Util::GetWorldFOVDegrees)
		RE::ImageSpaceData imageSpace{};           // the ImageSpace manager's data as it is (no base override)
		bool multipleLuminanceReferences = false;  // bUseMultipleLuminanceReferences:Display
		float reinhardWhiteScale = 1.0f;           // fReinhardWhiteScale:Display

		bool operator==(const Block& a_other) const
		{
			return hasSky == a_other.hasSky && skyMode == a_other.skyMode && skyHidden == a_other.skyHidden && weatherPct == a_other.weatherPct &&
			       gameHour == a_other.gameHour && currentWeather == a_other.currentWeather && previousWeather == a_other.previousWeather &&
			       horizonColor == a_other.horizonColor && hasSun == a_other.hasSun && sunPlaced == a_other.sunPlaced &&
			       sunVisibility == a_other.sunVisibility && sunBlendValid == a_other.sunBlendValid && sunBlend == a_other.sunBlend &&
			       sunDirection == a_other.sunDirection && sunOffset == a_other.sunOffset && moonCaster == a_other.moonCaster &&
			       moonColor == a_other.moonColor && moonDirection == a_other.moonDirection && sunBillboardTan == a_other.sunBillboardTan &&
			       masserBillboardTan == a_other.masserBillboardTan && secundaBillboardTan == a_other.secundaBillboardTan && worldFOV == a_other.worldFOV &&
			       std::memcmp(&imageSpace, &a_other.imageSpace, sizeof(imageSpace)) == 0 &&
			       multipleLuminanceReferences == a_other.multipleLuminanceReferences && reinhardWhiteScale == a_other.reinhardWhiteScale;
		}
	};

	/** @brief Fills the block. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	/** @brief The adopted snapshot's block, or a default one (no sky) before the first. */
	static const Block& FrameBlock(std::source_location a_where = std::source_location::current());
	/**
	 * @brief The block for game-side code: the game update's own snapshot (Snapshot::Building) on the game side of a running split,
	 * else the adopted one (FrameBlock). The sky colour grade runs in the sky's update on the game thread.
	 */
	static const Block& GameSideBlock(std::source_location a_where = std::source_location::current());
	/**
	 * @brief State::Setup, before the render graph's engine setup and every feature's SetupResources: loads the active preset and
	 * settles presetActive. CS's common defines read it (EFFECTS11, and Linear Lighting drops ENABLE_LL while a preset is
	 * active), and programs that resolve their defines at setup keep them until a shader cache clear, so it is settled first.
	 */
	void SetupPreset();
	virtual void SetupResources() override;
	virtual void Reset() override;
	virtual void ClearShaderCache() override;

	/** @brief Switches between Effects 11 and the pipeline that ran before it; bound to the Effects 11 toggle hotkey. */
	void ToggleEnabled();
	/** @brief Writes the "UseEffect" GLOBAL setting; go through PostProcessingMode::Set to keep the pipelines exclusive. */
	void SetUseEffect(bool enabled);
	/** @brief UseEffect is on in enbseries.ini; does not require a compiled preset. */
	bool IsUseEffectEnabled() const;
	/** @brief UseEffect on and a compiled preset is ready (Effects 11 actually drives the frame). */
	bool IsPresetEnabled() const;
	bool IsActive() const { return presetActive; }

	void DrawVolumetricRays();

	/** @brief Draws the ENB [RAYS] screen-space shafts from the sun, or from a moon at night, additively onto the main target. */
	void DrawSunRays();

	/** @brief Mirrors SunRaysData in SunRaysPS.hlsl: one sun ray pass's constants. */
	struct SunRaysData
	{
		float2 lightUV;
		float2 uvScale;
		float2 uvMax;
		float blurFactor;
		uint32_t stepCount;
		float3 lightDirection;
		float lightBillboardTan;
		float3 raysColor;
		float maskBrightness;
		float maskExponent;
		uint32_t weightedSteps;
		uint32_t useNoise;
		float invScreenWidth;
	};
	static_assert(sizeof(SunRaysData) == 80);

	void OnSkyUpdateColors(RE::Sky* a_sky);
	void OverrideWeather(RE::Sky* a_sky);
	void CheckCommonData();

	/**
	 * @brief For its lifetime, Effects11's settings read on native's game side (the Sky::Update hooks, while the render thread
	 * renders) blend by the time of day and weather of the snapshot the game side last built, as guest's game side does. The
	 * render side keeps the factors of the snapshot it renders. Does nothing anywhere else.
	 */
	class GameSideFactors
	{
	public:
		GameSideFactors();
		GameSideFactors(const GameSideFactors&) = delete;
		GameSideFactors& operator=(const GameSideFactors&) = delete;

	private:
		std::optional<SettingManager::ScopedFactors> scope;
	};
	void OverridePointLightColor(float3& a_color);

	struct DirectionalAmbientColors
	{
		RE::NiColor directionalAmbientColors[3][2];
	};
	void OverrideAmbientLighting(DirectionalAmbientColors& DirectionalAmbientColors);
	/**
	 * @brief During a transition between weathers with different presets, rescales the graded ambient cube towards
	 * the blend of each weather graded by its own preset values.
	 * @param a_sky The sky whose directional ambient cube a_graded was graded from.
	 * @param a_graded Ambient colours already graded at the blended preset values; corrected in place.
	 */
	void BlendGradedAmbient(RE::Sky* a_sky, DirectionalAmbientColors& a_graded);

	void ModifySky(RE::BSRenderPass* Pass);
	/** @brief The same from a sky object's type (DCLF's native sky reads captured values). */
	void ModifySky(std::uint32_t a_skyObjectType);
	/**
	 * @brief Whether Effects11 wants to replace the vanilla tonemap this frame.
	 *
	 * Queried by State::GetTonemapOwner() to arbitrate against Post Processing. Does not
	 * render anything; refreshes per-frame common data as a side effect.
	 */
	bool WantsTonemapOwnership();

	/**
	 * @brief Runs the ENB effect chain in place of the vanilla tonemap pass.
	 * @param a_input Render target holding the scene color to tonemap.
	 * @param a_output Render target receiving the tonemapped result.
	 * @return True only if the chain wrote the output; false means the caller must fall
	 *         back to the vanilla pass.
	 */
	bool RenderTonemap(RE::RENDER_TARGET a_input, RE::RENDER_TARGET a_output);

	/** @brief True when the effect chain replaced ISHDR for the frame being presented, leaving an SDR scene for HDR Display to expand. */
	bool ReplacedTonemapperThisFrame() const;

private:
	/**
	 * @brief Grades the weather colours in place with the current preset values.
	 * @return The sun scattering tint (scatteringSunColor unchanged when the effect is off).
	 */
	float3 GradeSkyColors(std::span<RE::NiColor, RE::TESWeather::ColorTypes::kTotal> a_colors) const;
	/** @brief Per-weather counterpart of BlendGradedAmbient for the sky colours graded by GradeSkyColors. */
	void BlendGradedWeathers(RE::Sky* a_sky, std::span<RE::NiColor, RE::TESWeather::ColorTypes::kTotal> a_graded) const;
	/** @brief Matches presetActive to IsPresetEnabled(), reloading the shader cache on a change when a_reloadShaders is set. */
	void SyncPresetActive(bool a_reloadShaders);
	bool presetActive = false;
	bool resourcesReady = false;
	/** @brief Creates the additive blend state shared by the ray passes on first use; false if creation failed. */
	bool EnsureAdditiveBlendState();
	/** @brief Compiles the sun ray shaders and (re)creates their half-res targets; false if anything failed. */
	bool EnsureSunRaysResources(uint32_t a_width, uint32_t a_height);

	uint tonemapReplacedFrame = UINT32_MAX;  ///< frameCount when the effect chain last wrote the tonemap output
	std::array<bool, static_cast<size_t>(E11Handoff::Feature::Count)> handedOff{};

	/** @brief The game side's factors (GameSideFactors), for Snapshot::Building()'s id. Game side. */
	std::uint64_t gameFactorsSnapshot = 0;
	SettingManager::Factors gameFactors;
	/** @brief gameFactors for the newest built snapshot, or null off native's game side. */
	const SettingManager::Factors* GameFactors();

	/** @brief Point light settings, resolved once per frame in CheckCommonData since OverridePointLightColor runs per light. */
	struct PointLightingParams
	{
		float curve = 1.0f;
		float desaturation = 0.0f;
		float intensity = 1.0f;
	} pointLighting;

	// The feature buffer is rebuilt several times per frame, so GetCommonBufferData's lookups are replayed from here
	PerFrame perFrameCache{};
	Util::FrameChecker perFrameCacheChecker;
};

#pragma warning(pop)
