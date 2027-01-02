#pragma once

#include "Effects11/SceneHandoff.h"
#include "Effects11/SettingManager.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/ImageSpaceValues.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <source_location>

// C4324: the aligned PerFrame cache member pads the struct
#pragma warning(push)
#pragma warning(disable: 4324)

struct Effects11 : Feature
{
public:
	virtual inline std::string GetName() override { return "Effects11"; }
	virtual inline std::string GetShortName() override { return "Effects11"; }
	virtual inline std::string GetDisplayName() override { return "Effects 11"; }
	virtual std::string_view GetCategory() const override { return "Post-Processing"; }
	virtual inline std::string_view GetShaderDefineName() override { return "EFFECTS11"; }
	bool HasShaderDefine(RE::BSShader::Type) override;

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.effects11.description", "Effects 11 loads ENB-style FX post-processing. Install multiple presets under Data/SKSE/Plugins/CommunityShaders/Effects11/Presets/<Name>/ (each with enbseries.ini + enbseries/), use a classic root/Data enbseries install as Legacy, or ship effects11/ inside a unified Presets pack. Hotswap does not modify root files."),
			{ T("feature.effects11.key_feature_1", "Runs ENB-style FX presets. Encrypted presets and effects with geometry shaders are skipped, and the menu names them"),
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

	/** @brief Sun color after the preset's sun desaturation and filter, normalized to a peak of 1; tints the sky scattering. Game side: the frame reads Block's. */
	float3 scatteringSunColor = { 1.0f, 1.0f, 1.0f };
	/** @brief Sun direction used for sky scattering; mirrored below the horizon while the sun disc is hidden. */
	float3 scatteringSunDirection = { 0.0f, 0.0f, 1.0f };
	/** @brief Angular radius of the [PROCEDURALSUN] disc, in radians; the adaptation sun mask covers it. */
	float proceduralSunAngularRadius = 0.0f;
	/** @brief Per-channel sunlight before over after the [ENVIRONMENT] direct lighting grade, from the last OverrideWeather. Game side: the frame reads Block's. */
	float3 directLightingUngradeScale = { 1.0f, 1.0f, 1.0f };

	PerFrame GetCommonBufferData();
	/** @brief Fills the [SKYSCATTERING] and cloud lighting fields of the per-frame buffer. */
	void UpdateSkyScattering(PerFrame& a_data);

	virtual void DrawSettings() override;
	virtual void Load() override;
	virtual void PostPostLoad() override;

	/** @brief What the effects read of the game, captured once per game update. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::Effects11;

		bool hasSky = false;
		float gameHour = 12.0f;
		// The weathers are local form ids after Location Weather. Before the first capture, an interior by day.
		SettingManager::Factors factors{ .timeOfDay2 = { 0.0f, 0.0f, 1.0f, 0.0f } };
		float interiorFactor = 1.0f;  // 0 or 1
		float nightDayFactor = 1.0f;  // 0 at the preset's night time, 1 at its day time
		float3 horizonColor{ 0, 0, 0 };

		bool hasSun = false;
		bool sunPlaced = false;          // the sun's and the sky's roots exist
		float sunVisibility = 0.0f;      // Util::GetSunVisibility
		bool sunBlendValid = false;      // the disc has a sky shader property
		float4 sunBlend{ 0, 0, 0, 0 };   // its blend colour, alpha in w
		float3 sunDirection{ 0, 0, 0 };  // Sky Sync's celestial direction
		float3 sunOffset{ 0, 0, 0 };     // the sun root's offset from the sky root

		// The moon Sky Sync lights from: its SkySync::Caster value (Zenith for none), light colour and direction.
		std::uint32_t moonCaster = 0;
		float4 moonColor{ 0, 0, 0, 0 };
		float3 moonDirection{ 0, 0, 0 };

		// The sky bodies' billboard half-angle tangents from the sky root; the sun falls back to the vanilla billboard's.
		float sunBillboardTan = 425.0f / 400.0f;
		float masserBillboardTan = 0.0f;
		float secundaBillboardTan = 0.0f;

		// What the sky's update left: OverrideWeather's members of the same names, and the game's volumetric lighting colour.
		float3 scatteringSunColor{ 1, 1, 1 };
		float3 directLightingUngradeScale{ 1, 1, 1 };
		float volumetricContribution = 0.0f;
		float3 volumetricColor{ 0, 0, 0 };

		Snapshot::ImageSpaceValues imageSpace{};  // the ImageSpace manager's data as it is (no base override)
		float reinhardWhiteScale = 1.0f;          // fReinhardWhiteScale:Display

		bool operator==(const Block&) const = default;
	};

	static void Capture(Snapshot::Builder& a_builder);

	/** @brief The adopted snapshot's block, or a default one (no sky) before the first. */
	static const Block& FrameBlock(std::source_location a_where = std::source_location::current());
	/** @brief The block for code that also runs on the game side: there it is the one of the snapshot the game's update built, else FrameBlock. */
	static const Block& GameSideBlock(std::source_location a_where = std::source_location::current());
	/**
	 * @brief Loads the active preset and settles presetActive. Runs before the render graph's setup and every feature's SetupResources:
	 * the common defines read presetActive, so a program built earlier would be built again.
	 */
	void SetupPreset();
	virtual void SetupResources() override;
	virtual void Reset() override;

	/** @brief Switches between Effects 11 and the pipeline that ran before it; bound to the Effects 11 toggle hotkey. */
	void ToggleEnabled();
	/** @brief Writes the "UseEffect" GLOBAL setting; go through PostProcessingMode::Set to keep the pipelines exclusive. */
	void SetUseEffect(bool enabled);
	/** @brief UseEffect is on in enbseries.ini; does not require a compiled preset. */
	bool IsUseEffectEnabled() const;
	/** @brief UseEffect on and a compiled preset is ready (Effects 11 actually drives the frame). */
	bool IsPresetEnabled() const;
	bool IsActive() const { return presetActive; }

#include "Effects11/SunRaysData.hlsli"

	/** @brief The mask, three blurs and the composite, in order. */
	static constexpr std::uint32_t kSunRaysPasses = 5;
	using SunRaysConstants = std::array<SunRaysData, kSunRaysPasses>;

	/** @brief Whether the frame draws the volumetric rays: they are on and the sun is up. Render thread. */
	bool DrawsVolumetricRays() const;

	/**
	 * @brief The constants of the ENB [RAYS] screen-space shafts from the sun, or from a moon at night. Nothing when the frame has none.
	 * Render thread.
	 */
	std::optional<SunRaysConstants> SunRays();

	void OnSkyUpdateColors(RE::Sky* a_sky);
	/** @brief Applies the preset's direct lighting grade to a sunlight colour; unchanged while the effect is off. */
	RE::NiColor GradeSunlight(const RE::NiColor& a_color) const;
	void OverrideWeather(RE::Sky* a_sky);
	void CheckCommonData();

	/**
	 * @brief The blend factors for SettingManager::ScopedFactors in the Sky::Update hooks, which run while the render thread renders:
	 * those of the snapshot the game side last built. Null anywhere else.
	 */
	const SettingManager::Factors* GameFactors() const;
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

	/** @brief Narrows the permutation's sun bit to the sun disc. Takes a BSSkyShaderProperty::SkyObject. */
	void ModifySky(std::uint32_t a_skyObjectType);
	/**
	 * @brief Whether Effects11 wants to replace the vanilla tonemap this frame.
	 *
	 * Queried by State::GetTonemapOwner() to arbitrate against Post Processing. Does not
	 * render anything; refreshes per-frame common data as a side effect.
	 */
	bool WantsTonemapOwnership();

	/**
	 * @brief Whether the effect chain replaced ISHDR this frame, leaving an SDR scene for HDR Display to expand. False means that the game's own
	 * tonemap draws.
	 */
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

	std::array<bool, static_cast<size_t>(E11Handoff::Feature::Count)> handedOff{};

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
