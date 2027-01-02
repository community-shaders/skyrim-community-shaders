#pragma once

#include "RenderGraph/ConstantFields.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/PresentationClock.h"
#include "Utils/ChangeKey.h"
#include "Utils/Setting.h"

#include "../../features/Physical Sky/Shaders/PhysicalSky/CloudConstants.hlsli"
#include "../../features/Physical Sky/Shaders/PhysicalSky/DiskPhaseConstants.hlsli"
#include "PhysicalSky/Aerosol.h"
#include "PhysicalSky/AtmosphereLutCache.h"
#include "PhysicalSky/CloudNoiseGenerator.h"
#include "PhysicalSky/CloudPlacement.h"
#include "PhysicalSky/Lightning.h"
#include "PhysicalSky/LocalNdf.h"
#include "PhysicalSky/Ndf.h"
#include "PhysicalSky/Storm.h"
#include "PhysicalSky/VoxelCloud.h"
#include <ORGModuleServices/Async/PublishedValue.h>

struct PhysicalSky final : public Feature
{
	/** @brief Binds the toggles to their frame variables, so there can be only one instance. */
	PhysicalSky();

	////////////////////////////////////////////////// Boilerplate

	// Metadata
	inline std::string GetName() override { return "Physical Sky"; }
	std::string GetDisplayName() override { return T("feature.physical_sky.name", "Physical Sky"); }
	inline std::string GetShortName() override { return "PhysicalSky"; }
	inline std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	inline std::string GetFeatureModLink() override { return MakeNexusModURL("999999"); }
	inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.physical_sky.description", "Physically based sky model for realistic sky gradients and other astronomical effects."),
			{
				T("feature.physical_sky.key_feature_1", "Physically based atmosphere and aerial perspective."),
				T("feature.physical_sky.key_feature_2", "Procedural sun disk and celestial lighting controls."),
				T("feature.physical_sky.key_feature_3", "Worldspace whitelist and interior override support."),
				T("feature.physical_sky.key_feature_4", "Cloud relighting and silver lining controls."),
			}
		};
	}

	// Functionality
	inline std::string_view GetShaderDefineName() override { return "PHYSICAL_SKY"; }
	inline bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	// Settings & UI
	void DataLoaded() override;
	void FormsUnloading() override;
	void FormsReloaded() override;
	void RestoreDefaultSettings() override;
	void LoadSettings(json& o_json) override;
	void LoadChangedSettings(json& a_document, std::span<const std::string_view> a_changed) override;
	void SaveSettings(json& o_json) override;
	json GetSettingMapEntrySchemas() const override;

	/** @brief Whether the adopted revision has the sky on, and the lighting mode and the cell allow it. */
	bool IsActive() const;
	/** @brief Whether Physical Sky rendered this frame. */
	bool IsRendering() const { return loaded && cbData.enabled; }
	/** @brief Whether the adopted revision has the volumetric clouds on. */
	bool VolumetricCloudsEnabled() const;
	/** @brief Whether the sky would render this frame if it were enabled, for Atmosphere and Fog's composite key. Render thread. */
	bool RendersWhenEnabled() const { return rendersWhenEnabled; }
	void DrawSettings() override;
	bool HasDebugSection() const override { return true; }
	void DrawDebugSection() override;
	void SettingsGeneral();
	void SettingsCelestials();
	void SettingsAtmosphere();
	void SettingsClouds();
	void SettingsVolumetricClouds();
	void SettingsWeatherEffects();
	void DrawCloudStatus();
	void DrawCloudLayerProfile();
	void DrawWeatherMapSection();
	/// Show an optional inline map, or the contents of the Editor's live map window.
	void DrawCloudWeatherPreview(bool middle, bool standalone = false);
	/// Draw global noise and texture inputs shared by the cloud layers.
	void DrawCloudResourcesSection();
	void DrawLowCloudSection();
	void DrawCloudMotionSection();
	void DrawCloudStormSection();
	void DrawCloudLightingSection();
	void DrawCirrusSection();
	void DrawCloudQualitySection();
	void DrawVanillaCloudSection();

	// Resources
	void SetupResources() override;
	/** @brief Whether the clouds' file textures and maps are loaded. */
	bool CloudInputsReady() const;

	/** @brief Physical Sky's snapshot block. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::PhysicalSky;

		std::string worldspace;  // the current worldspace's editor ID, or empty
		std::uint32_t screenWidth = 0;
		std::uint32_t screenHeight = 0;
		float sunTan = 0.f;  // billboards' half tangents as seen from the sky root, 0 for none
		float masserTan = 0.f;
		float secundaTan = 0.f;
		// Masser and Secunda: the texture the mesh has bound, and the full-moon texture. Empty for none.
		std::array<std::string, 2> moonBoundTexture{};
		std::array<std::string, 2> moonFullTexture{};
		bool operator==(const Block&) const = default;
	};

	/** @brief Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	// Draw
	void BeginRender() override;
	void EarlyPrepass() override;
	void Prepass() override;
	void PostPostLoad() override;

	////////////////////////////////////////////////// Feature Specific Data
	constexpr static std::array<float, 4> kClearTransmittance{ 1.f, 1.f, 1.f, 1.f };
	constexpr static std::array<float, 4> kClearLuminance{};
	constexpr static std::array<float, 4> kClearShadowVolume{ 1.f, 0.f, 0.f, 0.f };
	constexpr static uint16_t kTrLutW = 256;
	constexpr static uint16_t kTrLutH = 64;
	constexpr static uint16_t kMsLutW = 32;
	constexpr static uint16_t kMsLutH = 32;
	constexpr static uint16_t kSvLutW = 200;
	constexpr static uint16_t kSvLutH = 150;
	constexpr static uint16_t kApLutW = 32;
	constexpr static uint16_t kApLutH = 32;
	constexpr static uint16_t kApLutD = 32;

	struct WorldspaceInfo
	{
		float zBottom = -14500.f;
	};

	/** @brief Volumetric cloud cost settings written together by the Quality & Performance preset buttons. */
	struct CloudQualityPreset
	{
		float rayMarchRange;      // km
		float shadowVolumeRange;  // km
		float marchStepScale;
		int cloudBlurRadius;  // px
		bool cloudAmbientSHOnly;
		bool cloudHalfResTrace;
		bool cloudFastReconstruction;
		bool cloudCascadeShadows;
	};
	constexpr static CloudQualityPreset kCloudQualityLow = { 5.f, 4.f, 1.5f, 0, true, true, true, false };
	constexpr static CloudQualityPreset kCloudQualityMedium = { 10.f, 8.f, 0.8f, 1, true, false, true, true };
	constexpr static CloudQualityPreset kCloudQualityHigh = { 32.f, 8.f, 0.5f, 1, false, false, false, true };

	// The toggles change which graph clients and textures exist, so they are CS::Setting.
	struct Settings
	{
		CS::Setting<bool> enabled = true;
		bool enableAllExteriorCells = false;
		CS::Setting<bool> forceEnableAllInteriorCells = false;  // read by Sky Sync and Interior Sun on the game thread
		bool overrideDirLight = true;
		bool lightSkyStatics = true;
		float skyStaticsBrightness = 1.0f;
		bool halfResApShadow = false;
		float vanillaMix = 0;
		float trMix = 1;
		float apLumMix = 1;
		float apTrMix = 1;

		float2 cloudShadowRemapRange = float2{ 0, 1.f };

		// Linear RGB illuminance before extinction; working-gamut Y is in lux.
		float3 sunlightColor = float3{ 1.0f, 0.97f, 0.95f } * 10.f;
		float3 masserColor = float3{ 1.0f, 0.6f, 0.6f } * 0.1f;
		float3 secundaColor = float3{ 0.8f, 1.0f, 1.0f } * 0.05f;

		bool proceduralSun = true;
		float sunDiskRad = DirectX::XMConvertToRadians(0.53f);
		float masserDiskRad = DirectX::XMConvertToRadians(8.f);
		float secundaDiskRad = DirectX::XMConvertToRadians(4.f);
		// Off tints the disc with the weather's moon glare instead; its brightness stays derived from the light.
		bool masserDiscMatchLight = true;
		bool secundaDiscMatchLight = true;

		std::map<std::string, WorldspaceInfo> worldspaceWhitelist = {
			{ "Tamriel", { -14500.f } },
			{ "WindhelmWorld", { -14500.f } },
			{ "RiftenWorld", { -14500.f } },
			{ "MarkarthWorld", { -14500.f } },
			{ "WhiterunWorld", { -14500.f } },
			{ "SolitudeWorld", { -14500.f } },
			{ "WhiterunDragonsreachWorld", { -14500.f } },
			{ "DLC01FalmerValley", { 3000.f } },
			{ "DLC1HunterHQWorld", { -14500.f } },
			{ "DLC2SolstheimWorld", { 256.f } }
		};
		float fallbackZBottom = 0.f;
		float3 groundAlbedo = { .2f, .2f, .2f };

		float planetRadius = 6.36e3f;      // in km
		float atmosphereRadius = 6.42e3f;  // in km

		float rayleighFalloff = 1 / 8.69645f;                         // in km^-1
		float3 rayleighScatter = { 6.6049f, 12.345f, 29.413f };       // in megameter^-1 (sRGB band-averaged)
		float3 rayleighScatterAP1 = { 6.9344f, 12.0203f, 28.9100f };  // in megameter^-1 (AP1 band-averaged via CIE 1931 spectral integration)
		Aerosol::Type aerosolType = Aerosol::Type::Custom;
		float aerosolLoading = 1.f;
		float aerosolHumidity = 50.f;
		float aerosolFalloff = 1 / 1.2f;
		float aerosolPhaseG = 0.8f;
		float3 aerosolScatter = { 39.96f, 39.96f, 39.96f };
		float3 aerosolAbsorption = { 4.44f, 4.44f, 4.44f };
		float ozoneAltitude = 22.3499f + 35.66071f * .5f;  // in km
		float ozoneThickness = 35.66071f;
		float3 ozoneAbsorption = { 2.2911f, 1.5404f, 0 };        // sRGB band-averaged
		float3 ozoneAbsorptionAP1 = { 2.2499f, 1.6602f, 0.0f };  // AP1 band-averaged via CIE 1931 spectral integration

		// VANILLA CLOUDS
		bool enableVanillaClouds = true;
		float cloudRelightMix = 1.f;
		float cloudOriginalMix = 0.5f;
		float silverLiningMix = 1.f;
		float silverLiningSpread = 0.f;

		// VOLUMETRIC CLOUDS
		CS::Setting<bool> enableVolumetricClouds = false;
		float lightningIntensity = 0.f;  // zero restores vanilla weather lightning
		struct LightningSettings
		{
			float rate = 3.f;                       // requested discharges per minute
			float2 distanceRange = { 0.35f, 7.f };  // horizontal kilometres
			float radius = 600.f;                   // equivalent luminous cloud radius, metres
			float cloudLuminance = 1000.f;          // peak cd/m^2
			float channelLuminance = 1.0e7f;        // peak cd/m^2
			float channelRadius = 0.12f;            // metres
			int strokeCount = 3;
			float strokeDuration = 20.f;  // milliseconds, full optical pulse duration
			float strokeInterval = 90.f;  // milliseconds between stroke starts
			float strokeDecay = 0.65f;
			float groundChance = 35.f;            // percent
			float cloudBaseChance = 35.f;         // percent; the remainder is embedded cloud lightning
			float3 color = { 0.86f, 0.9f, 1.f };  // linear sRGB chromaticity
		};
		LightningSettings lightning;
		float rayMarchRange = kCloudQualityMedium.rayMarchRange;
		float shadowVolumeRange = kCloudQualityMedium.shadowVolumeRange;
		float marchStepScale = kCloudQualityMedium.marchStepScale;
		int cloudBlurRadius = kCloudQualityMedium.cloudBlurRadius;
		bool cloudAmbientSHOnly = kCloudQualityMedium.cloudAmbientSHOnly;
		bool cloudHalfResTrace = kCloudQualityMedium.cloudHalfResTrace;
		bool cloudFastReconstruction = kCloudQualityMedium.cloudFastReconstruction;
		bool cloudCascadeShadows = kCloudQualityMedium.cloudCascadeShadows;
		NdfSettings cloudMap = {};
		CloudLayer cloudLayer = {};
		CloudNoiseSettings cloudNoise = {};
		SceneBlend voxelClouds;
		SceneBlend supercellStorms;

		Aerosol::Optics GetAerosolOptics() const;
		void ApplyAerosolOptics();
		/// Validates the lightning controls after loading or scene interpolation.
		void SanitizeLightning();
	} settings;

	struct CbData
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

		// VOLUMETRIC CLOUDS (toggle + shadow-volume parameters for GetDirlightTransmittance)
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
		float4 lightningControl;         // generation, mask history valid, segment count, ownership
		float4 lightningPhotometry;      // cloud and channel cd/m^2, channel radius in m, cloud-base mode
		float4 lightningPlacement;       // pending query: distance bounds in game units, seed, base mode
		float4 lightningChannelEmitter;  // centroid and equivalent projected-area radius, game units
		float4 lightningPreparationPositionRadius;
		float4 lightningPreparationControl;  // base mode, history valid, active mask lane, preparing
		float4 diskAngularRadius;            // Sun, Masser, Secunda, directional light, in radians, independent of disc rendering mode.
		float3 dirLightBodyDir;              // towards the body lighting the scene, blended while the light swings between two
		uint dirLightDiskIndex;              // body whose disc phase the clouds show
		float4 dirLightDisc;                 // world direction to that body, and its glow weight fading out and back in across a swap
		float4 diskBillboardScale;
		float4 moonDiscRadiance[2];  // Masser, Secunda; w = 0: rgb is radiance per texture colour, 1: rgb is mean * solid angle / light Y for the glare tint, -1: vanilla
		// xy = sin/cos(diskAngularRadius.w)
		float4 dirLightDiskSinCos{ 0.f, 1.f, 0.f, 0.f };
	} cbData;
	STATIC_ASSERT_ALIGNAS_16(CbData);

	/** @brief A moon's drawn texture luminance relative to its full-moon texture, and both textures' mean linear colours (zero when unreadable). */
	struct MoonPhotometry
	{
		float phase = 1.f;
		float3 fullMean{};
		float3 currentMean{};
		std::string texturePath;  // bound texture the values were measured for
	};
	std::array<MoonPhotometry, 2> moonPhotometry;  // Masser, Secunda

	constexpr static uint32_t kDiskPhaseLutSize = 2048;
	struct DiskPhaseConstants
	{
		DISK_PHASE_FIELDS(CONSTANT_FIELD, CONSTANT_FIELD_ARRAY)
		bool operator==(const DiskPhaseConstants&) const = default;
	};
	/** @brief For DiskPhaseLut.cs.hlsl: finite-disc scattering, from the angular radii and the particle optics. */
	DiskPhaseConstants DiskPhaseParameters() const;
	PhysicalSkyLut::AtmosphereLutCache atmosphereLutCache;

	// Volumetric cloud resources, which VolumetricCloudsPasses keeps for the session.
	constexpr static uint16_t kShadowVolW = 256;
	constexpr static uint16_t kShadowVolH = 256;
	constexpr static uint16_t kShadowVolD = 64;
	constexpr static uint16_t kShadowMeanHeights = 64;
	constexpr static uint16_t kVolCubeSize = 64;
	constexpr static uint32_t kCloudBoundaryCells = 256;
	const GraphResources::Texture2D* texCloudBoundary = nullptr;
	const GraphResources::Texture2D* texCloudHeightBounds = nullptr;
	const GraphResources::Texture2D* texCloudHeightBoundsTiles = nullptr;
	const GraphResources::Texture2D* texCloudWeatherBounds = nullptr;
	const GraphResources::Texture2D* texStormTiles = nullptr;
	struct alignas(16) CloudBoundaryCB
	{
		float4 gridOriginSpacing;
		float4 fieldFrequencyWind;
		float4 shearAltitude;
		float4 evolution;
		float4 frameDimensions;
		float cloudCurvatureRadius;
		float bottomZ;
		uint gridCellCount;
		uint cloudFrameIndex;
		float4 localRect;
		float4 localAltitude;
		uint32_t traceScale;
		uint32_t padding[3] = {};
	};
	static_assert(sizeof(CloudBoundaryCB) == 144);

	const GraphResources::Texture2D* texVolTr = nullptr;           // full-resolution volumetric transmittance result
	const GraphResources::Texture2D* texVolLum = nullptr;          // full-resolution volumetric luminance result
	const GraphResources::Texture2D* texVolAux = nullptr;          // full-resolution cloud depth/metadata
	const GraphResources::Texture2D* texVolLowTr = nullptr;        // quarter-resolution trace transmittance
	const GraphResources::Texture2D* texVolLowLum = nullptr;       // quarter-resolution trace luminance
	const GraphResources::Texture2D* texVolLowAux = nullptr;       // quarter-resolution trace depth/metadata
	const GraphResources::Texture2D* texVolFilteredTr = nullptr;   // blurred transmittance for compositing
	const GraphResources::Texture2D* texVolFilteredLum = nullptr;  // blurred luminance for compositing
	const GraphResources::Texture2D* texVolFilteredAux = nullptr;
	const GraphResources::Texture2D* texVolHistoryTr = nullptr;
	const GraphResources::Texture2D* texVolHistoryLum = nullptr;
	const GraphResources::Texture2D* texVolHistoryAux = nullptr;
	const GraphResources::Texture2D* texVolCubeTr = nullptr;   // low-resolution cubemap transmittance result
	const GraphResources::Texture2D* texVolCubeLum = nullptr;  // low-resolution cubemap luminance result
	const GraphResources::Texture2D* texVolCubeAux = nullptr;
	const GraphResources::Texture2D* texVolCubeHistoryTr = nullptr;
	const GraphResources::Texture2D* texVolCubeHistoryLum = nullptr;
	const GraphResources::Texture2D* texVolCubeHistoryAux = nullptr;
	const GraphResources::Texture2D* texVolCubeTraceTr = nullptr;
	const GraphResources::Texture2D* texVolCubeTraceLum = nullptr;
	const GraphResources::Texture2D* texVolCubeTraceAux = nullptr;
	SkyLightning lightning;
	const GraphResources::Texture2D *texLightningTrace = nullptr, *texLightningMask = nullptr, *texLightningHistory = nullptr;
	const GraphResources::Texture2D *texLightningCubeTrace = nullptr, *texLightningCubeMask = nullptr, *texLightningCubeHistory = nullptr;
	const GraphResources::Texture2D *texLightningChannels = nullptr, *texLightningCubeLum = nullptr;
	const GraphResources::Texture3D* texShadowVolume = nullptr;  // cloud shadow volume 3D
	const GraphResources::Texture3D* texShadowVolumeRaw = nullptr;
	const GraphResources::Texture3D* texShadowVolumeHistory = nullptr;  // the previous frame's

	constexpr static float kShadowVolumeMaxDriftVoxels = 0.25f;  ///< Sun-direction drift, in voxels along a ray, that forces a fresh march
	const GraphResources::Texture2D* texCloudShadowMean = nullptr;

	std::array<bool, 2> showCloudWeatherPreview{};
	std::array<int, 2> cloudWeatherPreviewChannel{};

	CloudTexture baseShapeNoise;
	CloudFile cloudProfileLut;
	CloudTexture cloudAdjustmentLut;
	CloudFile importedShapeNoise;
	CloudFile importedAdjustmentLut;
	std::array<CloudFile, 3> adoptedCloudTextures;  // before the checks that may refuse one
	uint64_t adoptedCloudRevision = 0;              // ndfTexManager's at the last adoption
	CloudNoiseGenerator cloudNoiseGenerator;
	TextureManager ndfTexManager{ "Cloud Map" };
	NdfManager ndfManager;
	LocalNdfManager localNdfManager;
	CirrusMapManager cirrusMapManager;
	MidCloudMapManager midCloudMapManager;

	static constexpr uint32_t kCloudMsCalibrationSize = 49;

	// Volumetric cloud constants (compute-only)
	struct VolumetricCloudCB
	{
		PHYSSKY_CLOUD_CONSTANT_FIELDS(CONSTANT_FIELD, CONSTANT_FIELD_ARRAY)
	};
	static_assert(kCloudMsCalibrationSize == PHYSSKY_CLOUD_MS_CALIBRATION);
	const GraphResources::Texture2D *texVolStormMotion = nullptr, *texVolCubeStormMotion = nullptr;
	/** @brief Mirrors CloudReflectionLayer in CloudReflection.hlsli. */
	struct CloudReflectionLayer
	{
		float4 color;
		float4 metadata;
		float4 motion;
		float2 lightning;
		float transmission;
	};
	static_assert(sizeof(CloudReflectionLayer) == 60);
	const GraphResources::Texture2D *texVoxelTraceTr = nullptr, *texVoxelTraceLum = nullptr, *texVoxelTraceAux = nullptr, *texVoxelTraceMotion = nullptr, *texVoxelTraceLightning = nullptr;

	const GraphResources::Texture2D* texVolCloudAmbientSH = nullptr;
	const GraphResources::Texture2D* texCloudAmbientPartial = nullptr;
	const GraphResources::Texture2D* texCloudAmbientLighting = nullptr;
	static constexpr uint32_t kCloudAmbientVolumeWidth = 32;
	static constexpr uint32_t kCloudAmbientVolumeDepth = 16;
	static constexpr uint32_t kCloudAmbientCascadeCount = 4;
	const GraphResources::Texture3D* texCloudAmbientDensity = nullptr;
	std::array<std::array<const GraphResources::Texture3D*, 2>, kCloudAmbientCascadeCount> texCloudAmbientSource{};
	std::array<const GraphResources::Texture3D*, kCloudAmbientCascadeCount> texCloudAmbientView{};
	const GraphResources::Texture3D* texCloudAmbientSweep = nullptr;
	std::array<const GraphResources::Texture2D*, 2> texCloudAmbientLayout{};
	const GraphResources::Texture2D* texCloudAmbientBoundary = nullptr;
	std::array<uint32_t, kCloudAmbientCascadeCount> cloudAmbientIterations = {};
	bool cloudAmbientValid = false;
	std::string cloudAmbientWorldspace;
	uint32_t cloudAmbientUpdateIndex = 0;
	struct CloudAmbientVolumeCB
	{
		float4 phase;
		uint32_t cascade;
		uint32_t width;
		uint32_t reset;
		uint32_t iterations;
	};
	static_assert(sizeof(CloudAmbientVolumeCB) == 32);
	uint32_t volFrameIndex = 0;
	bool volMainHistoryValid = false;
	bool cloudWeatherChanged = false;
	bool volHistoryUnifiedMedium = false;
	float2 volHistoryFrameDim = {};
	float volHistoryCurvatureRadius = 0.f;
	struct CloudWindState
	{
		std::array<double, 2> lowOffset = {};
		std::array<double, 2> highOffset = {};
		double phase = 0.0;
		float2 shear = {};
		float disturbance = 0.f;
		double stormTime = 0.0;
	};
	CloudWindState volWind;
	CloudWindState volHistoryWind;
	float4x4 volHistoryViewProj = {};
	float3 volHistoryCamera = {};
	// What the clouds' weather bounds depend on. A change refreshes the bounds and keeps history.
	Util::ChangeKey<NdfType, TexNdfSettings, ProceduralNdfSettings, float, bool, bool, LowCloudSettings, MidCloudSettings,
		CirrusSettings, CloudLightingSettings, uint64_t, float, float, bool, float, float>
		volCloudSettingsKey;
	// What cloud history depends on. A change drops it.
	Util::ChangeKey<NdfType, TexNdfSettings, NdfNoiseTopology, uint64_t, bool, bool, bool, bool, bool, bool, uint32_t, bool,
		uint64_t, bool, float, float, std::string>
		volCloudHistoryKey;

	// Static low-cloud cross-section shown on the Clouds page.
	static constexpr uint32_t kCloudCrossSectionW = 512;
	static constexpr uint32_t kCloudCrossSectionH = 160;
	CloudMap2D texCloudCrossSection;
	bool cloudCrossSectionDirty = true;
	bool cloudCrossSectionReady = false;
	float2 cloudCrossSectionCamera = {};
	struct alignas(16) CloudCrossSectionCB
	{
		float4 field;       // frequency X/Y, base altitude (m), top altitude (m)
		float4 cameraSpan;  // camera X/Y (m), NDF span X/Y (m)
		float4 shape;       // bottom spread, spread height, softness, softness height
		float4 shape2;      // top expansion, density scale, unused, unused
	};
	static_assert(sizeof(CloudCrossSectionCB) == 64);

	const GraphResources::Texture2D* texUpperSunDepth = nullptr;
	static constexpr uint32_t kMiddleBoundsSize = 32, kMiddleBoundsLevels = 6;
	const GraphResources::Texture2D* texMiddleBounds = nullptr;
	const GraphResources::Texture2D* texUpperTiles = nullptr;
	// Volumetric cloud methods
	void SetupVolumetricResources();
	bool rendersWhenEnabled = false;  ///< BeginRender's checks but the toggle
	/** @brief A worker reads them, and AdoptCloudTextures takes them over. */
	void LoadCloudTextures();
	void AdoptCloudTextures();
	bool CloudTexturesWaiting() const;
	void UpdateCloudWind();
	/// The game seconds since the last render, 0 while paused. Lightning and the wind step by it.
	double frameGameDelta = 0.0;
	Snapshot::PresentationClock::GameClock gameClock;  ///< at the last BeginRender
	/// Resolves the worldspace-scoped storm and rejects invalid authored parameters.
	void UpdateCloudStorm(const std::string& worldspace);
	/// Whether an active storm replaces an object under the sky root. For the capture only, as it reads the object.
	/// StormReplacement judges the world's objects by their records.
	bool IsReplacedSkyGeometry(const RE::BSGeometry* geometry) const;
	CloudStormManager cloudStormManager;
	/// The storm replacement while the sky draws. BeginRender publishes it once a render, with its references as form ids.
	org::async::PublishedValue<const CloudStormManager::Replacement> skyReplacementSpec;
	/// skyReplacementSpec with its references looked up, for the sky's capture and the scene lane.
	org::async::PublishedValue<const CloudStormManager::Replacement> skyReplacement;
	std::shared_ptr<const CloudStormManager::Replacement> resolvedSpec;  ///< what skyReplacement was made from; game side
	/// Publishes skyReplacement again when the spec changed. Game side, at the capture.
	void ResolveSkyReplacement();
	/// Game side.
	void PublishReplacement(std::shared_ptr<const CloudStormManager::Replacement> a_replacement);
	VoxelCloudManager voxelCloudManager;
	/// All per-frame values of placed clouds come from it, not from the managers.
	CloudPlacement cloudPlacement;
	/// Follows the adopted cloud registration's maps.
	void BindCloudPlacement();
	/// The altitudes (km) the shadow volume covers: the low, middle and placed clouds.
	float2 CloudVolumeRangeKm() const;
	void SetCloudAltitudes();
	void RenderVolumetricClouds();
	/** @brief Brings loaded settings into the ranges the shaders need. */
	void SanitizeSettings();
	/// Rebuilds the low-cloud slab preview used by DrawCloudLayerProfile().
	void RenderCloudCrossSection();
};

CS_ASSERT_CONSTANT_LAYOUT(PhysicalSky::VolumetricCloudCB, PHYSSKY_CLOUD_CONSTANT_FIELDS);
