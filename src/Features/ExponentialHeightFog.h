#pragma once

#include "Buffer.h"
#include "Features/LightLimitFix.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

struct ExponentialHeightFog : Feature
{
private:
	static constexpr std::string_view MOD_ID = "180146";

public:
	ExponentialHeightFog();

	virtual inline std::string GetName() override { return "Exponential Height Fog"; }
	virtual std::string GetDisplayName() override { return T("feature.exponential_height_fog.name", "Exponential Height Fog"); }
	virtual inline std::string GetShortName() override { return "ExponentialHeightFog"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }

	virtual inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.exponential_height_fog.description", "Exponential Height Fog adds a realistic fog effect that increases in density with height, enhancing atmospheric depth and immersion in the game environment."),
			{ T("feature.exponential_height_fog.key_feature_1", "Added exponential height fog effect"),
				T("feature.exponential_height_fog.key_feature_2", "Adapted to vanilla fog settings"),
				T("feature.exponential_height_fog.key_feature_3", "Creates atmospheric depth") } };
	};

	virtual inline std::string_view GetShaderDefineName() override { return "EXP_HEIGHT_FOG"; }
	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	/** @brief Draws the ImGui settings UI for fog parameters and volumetric fog options. */
	virtual void DrawSettings() override;
	virtual void SetupResources() override;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief The settings block the shaders read (the FeatureData copy). Its layout is fixed. FogGpuBlock fills every member. */
	struct alignas(16) GpuSettings
	{
		uint enabled;
		uint useDynamicCubemaps;
		float startDistance;
		float fogHeight;
		float fogHeightFalloff;
		float fogDensity;
		float fogHeight2;
		float fogHeightFalloff2;
		float fogDensity2;
		float directionalInscatteringMultiplier;
		float directionalInscatteringAnisotropy;
		uint useSkyIBL;
		float4 inscatteringTint;
		float cubemapMipLevel;
		float sunlightAttenuationAmount;
		uint respectVanillaFogFade;
		uint disableVanillaFog;
		float4 fogInscatteringColor;
		float originalFogColorAmount;
		uint volumetricFogEnabled;
		float volumetricFogStartDistance;
		float volumetricFogNearFadeInDistance;
		float4 volumetricFogAlbedo;
		float4 volumetricFogEmissive;
		float volumetricDirectionalScatteringIntensity;
		float volumetricSkyLightingIntensity;
		float volumetricFogScatteringDistribution;
		float volumetricFogExtinctionScale;
		float volumetricLocalLightScatteringIntensity;
		float volumetricFogNoiseScale;  // noise frequency per unit; 0 = disabled
		float volumetricFogNoiseThreshold;
		float pad3;
		float3 volumetricFogNoiseVelocity;
		float pad0;
		float4 originalFogColorOverride;  // rgb = replaces the weather fog colour, a = blend amount
	};
	STATIC_ASSERT_ALIGNAS_16(GpuSettings);
	static_assert(sizeof(GpuSettings) == 208);

	/** @brief The CPU settings. The ones that change the frame's shape are CS::Setting. */
	struct Settings
	{
		CS::Setting<std::uint32_t> enabled = 0;
		CS::Setting<std::uint32_t> useDynamicCubemaps = 1;
		float startDistance = 0.0f;
		float fogHeight = 0.0f;
		float fogHeightFalloff = 0.2f;
		CS::Setting<float> fogDensity = 0.005f;
		float fogHeight2 = 0.0f;
		float fogHeightFalloff2 = 0.2f;
		CS::Setting<float> fogDensity2 = 0.0f;
		float directionalInscatteringMultiplier = 1.0f;
		float directionalInscatteringAnisotropy = 0.2f;
		CS::Setting<std::uint32_t> useSkyIBL = 1;
		float4 inscatteringTint = { 1.0f, 1.0f, 1.0f, 1.0f };
		float cubemapMipLevel = 8.0f;
		float sunlightAttenuationAmount = 1.0f;
		uint respectVanillaFogFade = 0;
		uint disableVanillaFog = 1;
		float4 fogInscatteringColor = { 0.0f, 0.0f, 0.0f, 1.0f };
		float originalFogColorAmount = 0.0f;
		CS::Setting<std::uint32_t> volumetricFogEnabled = 0;
		float volumetricFogStartDistance = 0.0f;
		float volumetricFogNearFadeInDistance = 1000.0f;
		float4 volumetricFogAlbedo = { 1.0f, 1.0f, 1.0f, 1.0f };
		float4 volumetricFogEmissive = { 0.0f, 0.0f, 0.0f, 0.0f };
		float volumetricDirectionalScatteringIntensity = 1.0f;
		float volumetricSkyLightingIntensity = 1.0f;
		float volumetricFogScatteringDistribution = 0.2f;
		CS::Setting<float> volumetricFogExtinctionScale = 1.0f;
		float volumetricLocalLightScatteringIntensity = 1.0f;
		float volumetricFogNoiseScale = 0.0f;  // noise frequency per unit; 0 = disabled
		float volumetricFogNoiseThreshold = 0.5f;
		float3 volumetricFogNoiseVelocity = { 0.0f, 0.0f, 0.0f };
		float4 originalFogColorOverride = { 1.0f, 1.0f, 1.0f, 0.0f };  // rgb = replaces the weather fog colour, a = blend amount
	} settings;

	/**
	 * @brief Skip drawing height fog while the world map is open.
	 * Drawing only: the volumetric prepass keeps accumulating its temporal history, so the fog is
	 * already converged when the map closes. CPU-side, so it is not part of the shader-visible Settings.
	 */
	static constexpr bool kDefaultDisableInWorldMap = true;  // Weather fog over map-camera distances hides the map.
	bool disableInWorldMap = kDefaultDisableInWorldMap;

	GpuSettings GetCommonBufferData() const;
	/** @brief Reports whether height fog contributes in the current scene. */
	bool IsActive() const { return loaded && settings.enabled && !IsSuppressed() && !IsHiddenInWorldMap(); }

	/** @brief The bits of a grid's flags. Must match VolumetricFogHas... in VolumetricFogLighting.hlsli and VolumetricFogCSCommon.hlsli. */
	enum VolumetricFogInput : std::uint32_t
	{
		kFogDirectionalShadowMap = 1u << 0,
		kFogConservativeDepth = 1u << 1,
		kFogIBL = 1u << 2,
		kFogSkylighting = 1u << 3,
		kFogPrevConservativeDepth = 1u << 4,
		kFogLocalLights = 1u << 5,
		kFogLocalShadowCache = 1u << 6,
		kFogEngineLocalShadows = 1u << 7,
	};

	/** @brief Must match the shaders' VolumetricFogConstants. */
	struct VolumetricFogCB
	{
		DirectX::XMUINT4 gridSizeAndFlags = {};
		float4 invGridSizeAndNearFade = {};
		float4 gridZParams = {};
		float4x4 clipToWorld = {};
		float4 frameJitterOffsets[16] = {};
		float4 historyParameters = {};  // x = near weight, y = miss sample count, z = far weight, w = unused
		float4 jitterParameters = {};   // x = LightScatteringSampleJitterMultiplier, y = StateFrameIndexMod8, zw = unused
		// The far grid continues from the near grid to the shared local range.
		DirectX::XMUINT4 farGridSizeAndFlags = {};
		float4 farInvGridSizeAndNearFade = {};
		float4 farGridZParams = {};
	};
	STATIC_ASSERT_ALIGNAS_16(VolumetricFogCB);

	/** @brief x, y and slices, and whether a volume's conservative depth reduces a cell per thread group. */
	struct GridSizes
	{
		DirectX::XMUINT4 nearSize = {};
		DirectX::XMUINT4 farSize = {};
		bool nearGroupReduce = false;
		bool farGroupReduce = false;
	};

	struct ConstantInputs
	{
		DirectX::XMUINT4 nearSize = {};
		DirectX::XMUINT4 farSize = {};
		std::uint32_t lightFlags = 0;  // LightInputs'
		bool temporal = false;
		bool historyValid = false;
		bool historyValidFar = false;
	};

	static D3D11_SAMPLER_DESC ShadowSamplerDesc();

	/** @brief LightLimitFix::DrawnShadowLights. */
	using EngineLocalShadows = std::array<LightLimitFix::LocalShadowData, LightLimitFix::SHADOW_MASK_CHANNEL_COUNT>;

	/** @brief The depth target whose slices EngineLocalShadows' lights index. */
	static constexpr std::uint32_t kEngineLocalShadowMaps = RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS;

	/** @brief What VolumetricFogLighting.hlsli reads this frame, for the fog's own volumes and Atmosphere and Fog's. */
	struct LightInputs
	{
		std::uint32_t flags = 0;  // VolumetricFogInput
		EngineLocalShadows engineShadows{};
	};

	/** @brief Render thread, in a commit. a_localLights: whether local lights scatter in the fog. */
	static LightInputs ReadLightInputs(bool a_localLights);

private:
	friend class ExponentialHeightFogPasses;

	static GridSizes GridSizesFor(float2 a_size, uint32_t a_nearPixelSize, uint32_t a_nearSlices, uint32_t a_middlePixelSize, uint32_t a_middleSlices);

	/** @brief The volumes' view depths: the near one ends where the far one starts. */
	struct VolumeDepths
	{
		double start = 0.0, nearEnd = 0.0, farEnd = 0.0;

		bool HasFar() const { return nearEnd + 1.0 < farEnd; }
	};
	VolumeDepths DepthsNow() const;

	/** @brief The frame's volumetric fog constants. */
	VolumetricFogCB BuildConstants(const ConstantInputs& a_inputs) const;

	/** @brief Shaders see height fog as disabled: an ENB preset replaces it without handing it back to CS, or the flat world map is open. */
	bool IsSuppressed() const;
	/** @brief The world map is open and the user chose not to draw height fog there. Accumulation is unaffected. */
	bool IsHiddenInWorldMap() const;
};
