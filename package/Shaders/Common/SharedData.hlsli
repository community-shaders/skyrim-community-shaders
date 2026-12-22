#ifndef __SHARED_DATA_DEPENDENCY_HLSL__
#define __SHARED_DATA_DEPENDENCY_HLSL__

#include "Common/FrameBuffer.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

#include "Common/NamespacedCBuffer.hlsli"
#include "Common/OrgResources.hlsli"

namespace SharedData
{
	static const uint TonemapOwnerVanilla = 0;
	static const uint TonemapOwnerPostProcessing = 1;
	static const uint TonemapOwnerEffects11 = 2;
	static const uint TonemapOwnerPostProcessingFallback = 3;

	ORG_SHARED_CBUFFER(SharedData, SharedData, 5)
	{
		float4 NSCB(SharedData, WaterData)[25];
		float4 NSCB(SharedData, DirLightDirection);
		float4 NSCB(SharedData, DirLightColor);
		float4 NSCB(SharedData, SunDirection);
		float4 NSCB(SharedData, SunColor);
		float4 NSCB(SharedData, MasserDirection);
		float4 NSCB(SharedData, MasserColor);
		float4 NSCB(SharedData, SecundaDirection);
		float4 NSCB(SharedData, SecundaColor);
		float4 NSCB(SharedData, CameraData);
		float4 NSCB(SharedData, BufferDim);
		float NSCB(SharedData, Timer);
		uint NSCB(SharedData, FrameCount);
		uint NSCB(SharedData, FrameCountAlwaysActive);
		ORG_SHARED_BOOL NSCB(SharedData, InInterior);  // If the current cell is an interior
		ORG_SHARED_BOOL NSCB(SharedData, HasDirectionalShadows);
		ORG_SHARED_BOOL NSCB(SharedData, InMapMenu);  // If the world/local map is open (note that the renderer is still deferred here)
		ORG_SHARED_BOOL NSCB(SharedData, HideSky);    // HideSky flag in WorldSpace, e.g. Blackreach
		float NSCB(SharedData, MipBias);            // Offset to mip level for TAA sharpness
		float NSCB(SharedData, WaterSystemHeight);  // TES::GetWaterHeight in camera-relative Z; -FLT_MAX when no water body found
		uint NSCB(SharedData, PostWaterComposite);
		uint NSCB(SharedData, ResetHistory);
		uint NSCB(SharedData, TonemapOwner);
		float4 NSCB(SharedData, AmbientSHR);
		float4 NSCB(SharedData, AmbientSHG);
		float4 NSCB(SharedData, AmbientSHB);
		float4 NSCB(SharedData, HDRData);
		float NSCB(SharedData, PreExposure);
		float NSCB(SharedData, RcpPreExposure);
		float NSCB(SharedData, PreviousPreExposure);
		float NSCB(SharedData, PreExposureHistoryRatio);
	};
	ORG_SHARED_VIEW(SharedData)
	ORG_SHARED_ARRAY_ALIAS(SharedData, SharedData, float4, WaterData, 25)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, DirLightDirection)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, DirLightColor)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, SunDirection)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, SunColor)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, MasserDirection)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, MasserColor)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, SecundaDirection)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, SecundaColor)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, CameraData)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, BufferDim)
	ORG_SHARED_ALIAS(SharedData, SharedData, float, Timer)
	ORG_SHARED_ALIAS(SharedData, SharedData, uint, FrameCount)
	ORG_SHARED_ALIAS(SharedData, SharedData, uint, FrameCountAlwaysActive)
	ORG_SHARED_ALIAS(SharedData, SharedData, bool, InInterior)
	ORG_SHARED_ALIAS(SharedData, SharedData, bool, HasDirectionalShadows)
	ORG_SHARED_ALIAS(SharedData, SharedData, bool, InMapMenu)
	ORG_SHARED_ALIAS(SharedData, SharedData, bool, HideSky)
	ORG_SHARED_ALIAS(SharedData, SharedData, float, MipBias)
	ORG_SHARED_ALIAS(SharedData, SharedData, float, WaterSystemHeight)
	ORG_SHARED_ALIAS(SharedData, SharedData, uint, PostWaterComposite)
	ORG_SHARED_ALIAS(SharedData, SharedData, uint, ResetHistory)
	ORG_SHARED_ALIAS(SharedData, SharedData, uint, TonemapOwner)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, AmbientSHR)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, AmbientSHG)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, AmbientSHB)
	ORG_SHARED_ALIAS(SharedData, SharedData, float4, HDRData)
	ORG_SHARED_ALIAS(SharedData, SharedData, float, PreExposure)
	ORG_SHARED_ALIAS(SharedData, SharedData, float, RcpPreExposure)
	ORG_SHARED_ALIAS(SharedData, SharedData, float, PreviousPreExposure)
	ORG_SHARED_ALIAS(SharedData, SharedData, float, PreExposureHistoryRatio)

	struct GrassLightingSettings
	{
		float Glossiness;
		float SpecularStrength;
		float SubsurfaceScatteringAmount;
		ORG_SHARED_BOOL OverrideComplexGrassSettings;

		float BasicGrassBrightness;
		float ComplexGrassThreshold;
		// Only read by the GRASS_OPTIMIZATIONS permutation, for grass drawn with an LOD mesh.
		float MidLODBrightness;
		float FarLODBrightness;
		float PBRWrappedLightingAmount;
		float SubsurfaceBalance;
		float CanopyOcclusion;
		float ClumpShading;
	};

	struct CPMSettings
	{
		ORG_SHARED_BOOL EnableComplexMaterial;
		ORG_SHARED_BOOL EnableParallax;
		ORG_SHARED_BOOL EnableTerrainParallax;
		ORG_SHARED_BOOL EnableHeightBlending;
		ORG_SHARED_BOOL EnableShadows;
		ORG_SHARED_BOOL EnableParallaxWarpingFix;
		uint2 pad0;
	};

	struct CubemapCreatorSettings
	{
		uint Enabled;
		float3 pad0;

		float4 CubemapColor;
	};

	struct TerraOccSettings
	{
		ORG_SHARED_BOOL EnableTerrainShadow;
		float3 Scale;
		float2 ZRange;
		float2 Offset;
		float ZBlur;
		float2 UVMax;
		float pad0;
	};

	struct LightLimitFixSettings
	{
		uint EnableLightsVisualisation;
		uint LightsVisualisationMode;
		float2 pad0;
		uint4 ClusterSize;
		uint EnableLocalShadows;
		uint LocalShadowSamples;
		float LocalShadowFilterRadius;
		float LocalShadowTexelSize;
	};

	struct WetnessEffectsSettings
	{
		row_major float4x4 OcclusionViewProj;

		float Time;
		float Raining;
		float Wetness;
		float PuddleWetness;

		ORG_SHARED_BOOL EnableWetnessEffects;
		float MaxRainWetness;
		float MaxPuddleWetness;
		float MaxShoreWetness;

		uint ShoreRange;
		float PuddleRadius;
		float PuddleMaxAngle;
		float PuddleMinWetness;

		float MinRainWetness;
		float SkinWetness;
		float WeatherTransitionSpeed;
		ORG_SHARED_BOOL EnableRaindropFx;

		ORG_SHARED_BOOL EnableSplashes;
		ORG_SHARED_BOOL EnableRipples;
		uint EnableVanillaRipples;
		float RaindropFxRange;

		float RaindropGridSizeRcp;
		float RaindropIntervalRcp;
		float RaindropChance;
		float SplashesLifetime;

		float SplashesStrength;
		float SplashesMinRadius;
		float SplashesMaxRadius;
		float RippleStrength;

		float RippleRadius;
		float RippleBreadth;
		float RippleLifetimeRcp;
		float WallRainDensity;

		float WallRainDropSize;
		float WallRainSpeed;
		float WallRainLayering;
		float WallRainNormalStrength;

		float WallRainWetness;
		float WallRainDarkening;
		ORG_SHARED_BOOL EnableWallRain;
		float WallRainTrailLength;
	};

	struct SkylightingSettings
	{
		row_major float4x4 OcclusionViewProj;
		row_major float4x4 ZenithViewProj;
		float4 OcclusionSHBasis4Pi;  // SH basis of the occlusion direction, times 4 pi (Monte Carlo weight)

		float4 PosOffset;   // xyz: cell origin in camera model space
		uint4 ArrayOrigin;  // xyz: array origin
		int4 ValidMargin;

		float3 ZenithOffset;  // eye movement since the zenith capture
		uint ZenithValid;

		float MinDiffuseVisibility;
		float MinSpecularVisibility;
		uint AccumulateOcclusion;  // 0 on zenith frames, whose capture is not a sky visibility sample
		uint pad0;
	};

	struct CloudShadowsSettings
	{
		float Opacity;
		float3 pad0;
	};

	struct LODBlendingSettings
	{
		float LODTerrainBrightness;
		float LODObjectBrightness;
		float LODObjectSnowBrightness;
		ORG_SHARED_BOOL DisableTerrainVertexColors;
		float LODTerrainGamma;
		float LODObjectGamma;
		float LODObjectSnowGamma;
		float pad0;
	};

	struct HairSpecularSettings
	{
		uint Enabled;
		float HairGlossiness;
		float SpecularMult;
		float DiffuseMult;
		uint EnableTangentShift;
		float PrimaryTangentShift;
		float SecondaryTangentShift;
		float HairSaturation;
		float SpecularIndirectMult;
		float DiffuseIndirectMult;
		float BaseColorMult;
		float Transmission;
		uint EnableSelfShadow;
		float SelfShadowStrength;
		float SelfShadowExponent;
		float SelfShadowScale;
		uint HairMode;  // 0: Kajiya-Kay, 1: Marschner
		uint3 pad;
	};

	/** @brief Terrain Variation feature settings. */
	struct TerrainVariationSettings
	{
		uint enableMeshSupport;  ///< 1 = apply variation to landscape-textured meshes.
		uint3 pad;
	};

	struct IBLSettings
	{
		uint EnableIBL;
		uint PreserveFogLuminance;
		uint UseStaticIBL;
		float DALCAmount;
		float EnvIBLScale;
		float SkyIBLScale;
		float EnvIBLSaturation;
		float SkyIBLSaturation;
		float FogAmount;
		uint DALCMode;  // 0: Luminance Ratio, 1: Color Ratio, 2: DALC + Sky, 3: DALC + Sky (Directional)
		uint EnableReflectionFallback;
		float ReflectionFallbackDistance;
		uint ENBSkyFalloff;  // Effects 11 owns IBL: darken sky irradiance from below
		float pad0;
		float pad1;
		float pad2;
	};

	struct ExtendedTranslucencySettings
	{
		uint MaterialModel;  // [0,1,2,3] The MaterialModel
		float Reduction;     // [0, 1.0] The factor to reduce the transparency to matain the average transparency [0,1]
		float Softness;      // [0, 2.0] The soft remap upper limit [0,2]
		float Strength;      // [0, 1.0] The inverse blend weight of the effect
	};

	struct LinearLightingSettings
	{
		uint isMainOrLoadingMenu;
		float diffuseGamma;
		float directionalLightMult;
		float pointLightMult;
		float ambientMult;
		float glowmapMult;
		float effectLightingMult;
		float membraneEffectMult;
		float bloodEffectMult;
		float projectedEffectMult;
		float deferredEffectMult;
		float otherEffectMult;
		float particleEffectMult;
		float lightSpriteEffectMult;
		float fireEffectMult;
		float fireEffectCurve;
		float diffuseCurve;
		float diffuseWhiteReflectance;
		float2 pad;
	};

	struct ENBSettings
	{
		uint Enable;
		float ColorPow;
		float LightSpriteIntensity;
		float FireIntensity;

		float FireCurve;
		float3 pad0;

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
		float SkyScaleMultiplier;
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

		float3 VolumetricRaysSkyColor;
		uint VolumetricFogEnableShadows;

		uint VolumetricRaysSampleCount;
		uint GameVolumetricRaysDisableDithering;
		float2 GameVolumetricRaysPad0;

		float3 GameVolumetricRaysLightScale;
		float GameVolumetricRaysCustomContribution;

		float3 GameVolumetricRaysCustomColor;
		float GameVolumetricRaysPad1;
	};
	struct TerrainBlendingSettings
	{
		uint Enabled;
		uint3 _padding;
	};

	struct ViewAtmosphereSettings
	{
		uint enabled;
		uint nearPixelSize;
		uint nearSlices;
		uint middlePixelSize;
		uint middleSlices;
		uint distantPixelSize;
		uint distantSlices;
		uint historyMissSamples;
		float nearRange;
		float localRange;
		float historyWeight;
		float sampleJitter;
		float shadowBias;
		float depthDistribution;
		float lookupJitter;
		float padding;
	};

	struct ExponentialHeightFogSettings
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
		float volumetricFogNoiseScale;
		float volumetricFogNoiseThreshold;
		float pad3;
		float3 volumetricFogNoiseVelocity;
		float pad0;
		float4 originalFogColorOverride;
	};

	struct TruePBRSettings
	{
		float VertexAOStrength;
		uint EnableMicroShadows;
		float MicroShadowStrength;
		uint pad;
	};

	struct SkinData
	{
		float4 skinParams;
		float4 skinParams2;
		float4 skinDetailParams;
		float4 sssParams;
		float4 fuzzParams;
		float4 physicalParams;
		float4 wetParams;
	};

	struct ExtendedHorizonSettings
	{
		float farWaterDistance;
		float3 pad;
	};

	struct PhysSkyData
	{
		// DYNAMIC
		float2 texDim;
		float2 rcpTexDim;  //
		float2 frameDim;
		float2 rcpFrameDim;  //

		float zCameraPlanet;
		float3 sunDir;  //
		float3 sunlightColor;
		float trMix;  //
		float3 masserDir;
		float apLumMix;  //
		float3 masserColor;
		float apTrMix;  //
		float3 secundaDir;
		float sunDiskCos;  //
		float3 secundaColor;

		// GENERAL
		uint enabled;  //
		uint directionalLightEnabled;
		float vanillaMix;

		// WORLD
		float zBottom;
		float rPlanet;  //
		float rAtmosphere;
		float3 groundAlbedo;  //

		// ATMOSPHERE
		float2 cloudShadowRemapRange;

		float aerosolFalloff;
		float aerosolPhaseG;  //
		float3 aerosolScatter;
		uint halfResApShadow;  //
		float3 aerosolAbsorption;

		float rayleighFalloff;
		float3 rayleighScatter;  //

		float ozoneAltitude;  //
		float ozoneThickness;
		float3 ozoneAbsorption;  //

		// CLOUDS (VANILLA)
		uint enableVanillaClouds;
		float cloudRelightMix;
		float cloudOriginalMix;
		float silverLiningMix;  //
		float silverLiningSpread;

		// VOLUMETRIC CLOUDS
		uint enableVolumetricClouds;
		float shadowVolumeRange;
		float lowestCloudAltitude;  //
		float highestCloudAltitude;
		float3 volCloudScatter;  //
		uint volCloudUseSun;
		float3 volCloudAbsorption;  //
		float volCloudLowBottom;
		float volCloudLowThickness;

		// SETTINGS
		uint lightSkyStatics;
		float skyStaticsBrightness;  //
		float4 lightningPositionRadius;
		float4 lightningEndPosition;
		float4 lightningColorIntensity;
		float4 lightningControl;
		float4 lightningPhotometry;
		float4 lightningPlacement;
		float4 lightningChannelEmitter;
		float4 lightningPreparationPositionRadius;
		float4 lightningPreparationControl;  // base mode, history valid, active mask lane, preparing
		float4 diskAngularRadius;            // Sun, Masser, Secunda, directional light
		float3 dirLightBodyDir;
		uint dirLightDiskIndex;
		float4 dirLightDisc;
		float4 diskBillboardScale;
		float4 moonDiscRadiance[2];  // Masser, Secunda; w = 0: rgb is radiance per texture colour, 1: rgb is mean * solid angle / light Y for the glare tint, -1: vanilla
	};

	struct RealRainSettings
	{
		uint Enable;
		float MotionStretch;
		float MotionTransparency;
		float FallPhase;
		float4 TextureBounds;
		float2 TextureRadiusScale;
		float RainVisibility;
		float ShellVisibility;
		float4 DropVelocity;
		float RainRate;
		float ShellDensity;
		float Storminess;
		float CurtainChance;      // Share of gust squares whose sheet is a curtain
		float4 Gust;              // xy: air drift with the wind, m; z: gust time, s; w: gust strength
		float4 Wind;              // xy: direction the wind blows towards; z: speed, m/s; w: gust at the camera
		float4 GustPush;          // xy: drop push so far, game units; zw: its velocity, game units/s
		float4 WindSwing;         // xy: mean wind direction; z: storm swing amplitude, radians; w: unused
		float4 CameraVelocity;    // xy: eased horizontal camera velocity, game units per real second; zw: unused
		float4 MotionHistory;     // x: real s since the newest history sample; y: samples per real s; z: samples filled; w: unused
		float4 SkyUpper;          // rgb: weather's upper sky colour, scene space; w: 1 when set (exteriors)
		float4 SkyHorizon;        // rgb: weather's horizon colour, scene space; w: unused
		float4 CloudColor;        // rgb: vanilla cloud layers' mean colour, scene space; w: their cover, 0-1
		uint LightCount;          // Lights in LightPosition and LightColor
		float CurtainStrength;    // Times the weather's rain a curtain's core holds
		float ShellOverlap;       // Streaks a near shell pixel tests per drop size; the far shell tests one fewer
		float RainContrast;       // Contrast between the ground and sky a near drop shows; 1 is physical
		float4 ShellClasses[3];   // Rain shells' drop size classes: x: fall speed scale; y: cross-section, m^2/m^3; z: drops per m^3; w: diameter span
		float4 ShellRain;         // x: drop size distribution slope, 1/mm; y: all shell classes' cross-section, m^2/m^3; zw: unused
		float4 LightPosition[8];  // xyz: world position, game units; w: falloff softening, game units^2
		float4 LightColor[8];     // rgb: colour, scene space; w: fade
	};

	struct ProceduralSunSettings
	{
		uint enabled;
		float sunDiskCos;
		float diskIntensity;
		float edgeSoftness;

		uint haloEnabled;
		float sunHaloCos;
		float haloIntensity;
		float haloFalloff;

		float cloudOcclusionStrength;
		float sunQuadModelRadius;
		float2 pad0;
	};

	struct ProceduralAuroraSettings
	{
		float4 FringeColor;  // xyz: lower edge color, w: lower edge amount
		float4 BodyColor;    // xyz: main curtain color, w: storm level of the current night (0..1)
		float4 CrownColor;   // xyz: top color in display space, w: height where the top color starts
		float Brightness;
		float Time;      // animation clock (speed and night strength already applied)
		float Softness;  // 0 crisp .. 1 soft and see-through
		float RayStrength;
		float Seed;
		float CoronaAmount;  // corona brightness tonight, 0 hides it
		uint Enabled;
		float pad0;
		float3 Atmosphere;        // x: vanilla aurora visibility (0..1), y: haze amount, z: nebula glow
		float CurtainSize;        // curtain width and height relative to the default
		float CurtainCount;       // curtains drawn, 1 .. 7; a fraction fades the last one in or out
		float3 BodyDisplayColor;  // main curtain color in display space
		float4 RibbonMotion[7];   // per curtain, once a frame: x sway, y breathe, z swell, w ripple angle
		float4 CoronaMotion;      // xy: drift, z: breath, w: rock angle
		float4 SkyMotion;         // x: surge, y: corona side angle, z: corona pulse
	};

	struct AtmosphericOpticsSettings
	{
		float4 Crystals;  // x: ring, y: plates, z: columns, w: parhelic band, each 0..1
		float4 Look;      // x: washout, y: plate wobble, z: strength (0 = off), w: sun halo brightness
		float Time;
		uint Enabled;
		float2 MoonLight;  // x: Masser, y: Secunda, phase and fade
		float4 Moons;      // x: droplet size in micrometres, y: corona strength, z: pillar brightness, w: moon halo brightness
	};

	ORG_SHARED_CBUFFER(FeatureData, FeatureData, 6)
	{
		GrassLightingSettings NSCB(SharedData, grassLightingSettings);
		CPMSettings NSCB(SharedData, extendedMaterialSettings);
		CubemapCreatorSettings NSCB(SharedData, cubemapCreatorSettings);
		TerraOccSettings NSCB(SharedData, terraOccSettings);
		LightLimitFixSettings NSCB(SharedData, lightLimitFixSettings);
		WetnessEffectsSettings NSCB(SharedData, wetnessEffectsSettings);
		SkylightingSettings NSCB(SharedData, skylightingSettings);
		CloudShadowsSettings NSCB(SharedData, cloudShadowsSettings);
		LODBlendingSettings NSCB(SharedData, lodBlendingSettings);
		HairSpecularSettings NSCB(SharedData, hairSpecularSettings);
		TerrainVariationSettings NSCB(SharedData, terrainVariationSettings);
		IBLSettings NSCB(SharedData, iblSettings);
		ExtendedTranslucencySettings NSCB(SharedData, extendedTranslucencySettings);
		LinearLightingSettings NSCB(SharedData, linearLightingSettings);
		ENBSettings NSCB(SharedData, enbSettings);
		TerrainBlendingSettings NSCB(SharedData, terrainBlendingSettings);
		ExponentialHeightFogSettings NSCB(SharedData, exponentialHeightFogSettings);
		TruePBRSettings NSCB(SharedData, truePBRSettings);
		SkinData NSCB(SharedData, skinData);
		ExtendedHorizonSettings NSCB(SharedData, extendedHorizonSettings);
		PhysSkyData NSCB(SharedData, physSkyData);
		RealRainSettings NSCB(SharedData, realRainSettings);
		ViewAtmosphereSettings NSCB(SharedData, viewAtmosphereSettings);
		ProceduralSunSettings NSCB(SharedData, proceduralSunSettings);
		ProceduralAuroraSettings NSCB(SharedData, proceduralAuroraSettings);
		AtmosphericOpticsSettings NSCB(SharedData, atmosphericOpticsSettings);
	};
	ORG_SHARED_VIEW(FeatureData)
	ORG_SHARED_ALIAS(FeatureData, SharedData, GrassLightingSettings, grassLightingSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, CPMSettings, extendedMaterialSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, CubemapCreatorSettings, cubemapCreatorSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, TerraOccSettings, terraOccSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, LightLimitFixSettings, lightLimitFixSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, WetnessEffectsSettings, wetnessEffectsSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, SkylightingSettings, skylightingSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, CloudShadowsSettings, cloudShadowsSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, LODBlendingSettings, lodBlendingSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, HairSpecularSettings, hairSpecularSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, TerrainVariationSettings, terrainVariationSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, IBLSettings, iblSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, ExtendedTranslucencySettings, extendedTranslucencySettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, LinearLightingSettings, linearLightingSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, ENBSettings, enbSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, TerrainBlendingSettings, terrainBlendingSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, ExponentialHeightFogSettings, exponentialHeightFogSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, TruePBRSettings, truePBRSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, SkinData, skinData)
	ORG_SHARED_ALIAS(FeatureData, SharedData, ExtendedHorizonSettings, extendedHorizonSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, PhysSkyData, physSkyData)
	ORG_SHARED_ALIAS(FeatureData, SharedData, RealRainSettings, realRainSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, ViewAtmosphereSettings, viewAtmosphereSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, ProceduralSunSettings, proceduralSunSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, ProceduralAuroraSettings, proceduralAuroraSettings)
	ORG_SHARED_ALIAS(FeatureData, SharedData, AtmosphericOpticsSettings, atmosphericOpticsSettings)

	ORG_HEADER_SRV(Texture2D<float4>, DepthTexture, 17)

	// Get a int3 to be used as texture sample coord. [0,1] in uv space
	int3 ConvertUVToSampleCoord(float2 uv)
	{
		uv = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(uv);
		return int3(uv * BufferDim.xy, 0);
	}

	// Get a raw depth from the depth buffer. [0,1] in uv space
	float GetDepth(float2 uv)
	{
		return DepthTexture.Load(ConvertUVToSampleCoord(uv)).x;
	}

	float GetScreenDepth(float depth)
	{
		return (CameraData.w / (-depth * CameraData.z + CameraData.x));
	}

	float4 GetScreenDepths(float4 depths)
	{
		return (CameraData.w / (-depths * CameraData.z + CameraData.x));
	}

	float GetScreenDepth(float2 uv)
	{
		float depth = GetDepth(uv);
		return GetScreenDepth(depth);
	}

	// Returns water data for the tile containing worldPosition (camera-relative XY).
	float4 GetWaterData(float3 worldPosition)
	{
		// floor keeps negative coordinates and cell borders exact
		float2 absolutePosition = worldPosition.xy + FrameBuffer::CameraPosAdjust.xy;
		int2 cellInt = (int2)(floor(absolutePosition / 4096.0) - floor(FrameBuffer::CameraPosAdjust.xy / 4096.0)) + 2;  // 5x5 cell grid

		uint waterTile = (uint)clamp(cellInt.x + (cellInt.y * 5), 0, 24);  // remap xy to 0-24

		float4 waterData = float4(1.0, 1.0, 1.0, -2147483648);

		[flatten] if (cellInt.x < 5 && cellInt.x >= 0 && cellInt.y < 5 && cellInt.y >= 0)
			waterData = WaterData[waterTile];

		return waterData;
	}

	float3 GetAmbient(float3 normal)
	{
		return SphericalHarmonics::Unproject(AmbientSHR, AmbientSHG, AmbientSHB, normal);
	}
}
#endif  // __SHARED_DATA_DEPENDENCY_HLSL__
