#pragma once

#include "Buffer.h"
#include "RTGI/LightGrid.h"
#include "RTGI/SceneTracker.h"

/**
 * @brief Global illumination and reflections from world space probes. Replaces the game's ambient light.
 *
 * Probes are placed on demand on three nested grids around the camera. The GPU assigns and schedules them without the CPU.
 * Compute shaders trace their rays against a BVH of the loaded world (see RTGIScene::SceneTracker), distant probes less
 * often. Diffuse light for opaque surfaces is gathered from the probes at up to two pixels per 8x8 block, then upscaled.
 * Reflections use the same probes for nearby surfaces and a filtered cube map for the sky, weighted by the sky visibility
 * stored in the probes.
 */
struct RTGI : Feature
{
public:
	virtual bool IsCore() const override { return true; }

	virtual inline std::string GetName() override { return "RTGI"; }
	virtual std::string GetDisplayName() override { return T("feature.rtgi.name", "Raytraced Global Illumination"); }
	virtual inline std::string GetShortName() override { return "RTGI"; }
	virtual inline std::string_view GetShaderDefineName() override { return "RAYTRACED_GI"; }
	virtual bool HasShaderDefine(RE::BSShader::Type) override { return true; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.rtgi.description", "Replaces the game's flat ambient light with light traced through the world: ambient light, sun and lamps bounce off what surrounds a surface, on and off screen. Shiny surfaces reflect it."),
			{ T("feature.rtgi.key_feature_1", "Probes traced against the real geometry of the loaded world"),
				T("feature.rtgi.key_feature_2", "Light that bounces more than once, with its colour"),
				T("feature.rtgi.key_feature_3", "Runs on DirectX 11 without ray tracing hardware"),
				T("feature.rtgi.key_feature_4", "Follows weather and time of day. Characters and loose objects are reflected where they are on screen"),
				T("feature.rtgi.key_feature_5", "Reflections on metal, wet ground and water that do not leak through walls") } };
	}

	virtual void SetupResources() override;
	virtual void DataLoaded() override;
	virtual void ClearShaderCache() override;
	virtual void PostPostLoad() override;
	virtual void GameReset() override;
	virtual void Reset() override;
	virtual void Prepass() override;
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Updates the scene and the probes, and gathers the irradiance for the screen. */
	void DrawIrradiance();
	/** @brief Draws the selected debug view over the scene. Call after the whole world is drawn. */
	void DrawDebugView();
	/** @brief Whether RTGI runs: its requirements are met, its shaders are compiled, and Diffuse Light or Reflections is on. */
	bool Works() const { return problem == Problem::kNone && SwitchedOn(); }
	/** @brief Whether the probes hold light. While a new area is traced they do not yet. */
	bool IsLit() const { return forwardReady; }
	/** @brief Whether surfaces get the probes' light in place of the game's ambient light. */
	bool LightsSurfaces() const { return forwardReady && settings.DiffuseLight; }
	/** @brief Each pixel's mean incoming radiance, linear. */
	ID3D11ShaderResourceView* GetIrradiance() const { return irradianceTexture->srv.get(); }
	/** @brief Bent normal, and ambient visibility in alpha. */
	ID3D11ShaderResourceView* GetOcclusion() const { return occlusionTexture->srv.get(); }

	/** @brief Traces what smooth surfaces in the G-buffer reflect, and adds it to the main target. Call after the deferred composite, whose light the rays see. */
	void ReflectOnSurfaces();
	/** @brief Traces what water reflects. Call right before the game draws its reflection pass, whose inputs it shares. */
	void ReflectInWater();
	/** @brief Whether a water draw with this pixel descriptor leaves its reflection to CompositeWater */
	bool DefersReflection(uint a_pixelDescriptor) const;
	/** @brief Adds the output for the waves to the render targets of a water draw */
	void BindWaterWaves();
	/** @brief Adds the reflections to the water that was drawn since the last call. a_target holds that water */
	void CompositeWater(RE::RENDER_TARGET a_target);

	/** @brief Cube map of the light around the camera without the sky's, and the sky's visibility in alpha. */
	ID3D11ShaderResourceView* GetFarField() const { return farFieldTexture->srv.get(); }
	/** @brief Binds the resources of Forward.hlsli to the compute stage, or unbinds them. */
	void BindCompute(bool a_bind);
	/** @brief Rebuilds the light grid from this frame's lights, given relative to the camera. */
	void PlaceLights(std::span<const RTGIScene::LightGrid::Sphere> a_lights);

	struct Settings
	{
		bool DiffuseLight = true;      ///< The probes' light takes the place of the game's ambient light and ambient occlusion
		bool Reflections = true;       ///< Reflections come from the probes. With both off nothing is traced
		uint UpdatesPerSecond = 3000;  ///< Of all probes together. New ones count towards it but never wait. The sharp maps for reflections have as many again
		float Hysteresis = 0.97f;      ///< Share of its previous light a probe keeps per update at 60 per second. Converted to the real time between updates
		float SkyIntensity = 1.0f;     ///< Multiplier for the sky in reflections, except those of water
		float DiffuseBoost = 1.0f;     ///< Colours that light bounces off are raised to the power of 1 / this
		float SkylightLeaking = 0.1f;  ///< Share of the ambient light that rays bring from surfaces far away, as if walls let it through
		uint InteriorSun = 1;          ///< Directional light of interiors without shadows for it. 0: on surfaces and ray hits, 1: only on ray hits, 2: only on ray hits, with traced shadows
		bool MultiBounce = true;
		bool AmbientOcclusion = true;    ///< For ambient light, reflections and all lights, below the probe spacing
		float NormalBias = 0.1f;         ///< Metres in the finest grid. Doubles with the spacing, like the next
		float ViewBias = 0.3f;           ///< Metres
		float SurfaceDistance = 0.3f;    ///< Metres. Probes closer to a surface move away
		bool ReflectionParallax = true;  ///< Correct the direction in which the probes are read for reflections by the distance of what they see
		uint DebugView = 0;
		bool LogStatistics = false;
	} settings;

private:
	// Many of these are repeated by the shaders. Mirrors Common.hlsli
	static constexpr uint kGrids = 3;
	static constexpr int kGridSide = 64;  ///< Points of a grid per axis
	static constexpr uint kPlaces = kGrids * kGridSide * kGridSide * kGridSide;
	static constexpr DirectX::XMINT3 kNearCounts{ 16, 16, 8 };  ///< Box around the camera in the finest grid that always has probes
	static constexpr uint kProbes = 16384;                      ///< Pool size
	static constexpr uint kFineSide = 2048;                     ///< Texels of the texture with the sharp maps. Mirrors Fine.hlsli, like the next
	static constexpr uint kFineCells = 28 * 28;                 ///< Parts of the texture that have one map or several smaller ones
	static constexpr uint kFineMips = 3;                        ///< Of the sharp maps, each for a larger roughness. Mirrors FINE_ROUGHNESS in Fine.hlsli
	static constexpr uint kFineCounters = 128;                  ///< Of one frame. Mirrors SET in AssignFineCS.hlsl
	static constexpr uint kMirrorDepthMips = 5;                 ///< Mirrors MIRROR_DEPTH_MIPS in MirrorRays.hlsli
	static constexpr uint kTilesAcross = 128;                   ///< Probes per atlas row
	static constexpr uint kMaxRequests = 8192;                  ///< Probe requests per turn
	static constexpr uint kRaysPerProbe = 256;
	static constexpr uint kPlacingRays = 32;
	static constexpr uint kFewRays = 64;       ///< Per probe in a turn with many new ones
	static constexpr uint kMostRays = 524288;  ///< Of all probes per turn
	// Of the radiance cache. Mirrors RadianceCache.hlsli
	static constexpr uint kCacheBuckets = 16384;
	static constexpr uint kPurgeTurns = 8;             ///< In which all buckets are searched for old tiles
	static constexpr uint kCacheSlots = 262144;        ///< Of the hash table
	static constexpr uint kCacheTiles = 131072;        ///< With the light of the slots in use
	static constexpr uint kCacheCells = 4;             ///< Of a tile, at the finest level
	static constexpr uint kCacheTile = 5;              ///< Of all levels
	static constexpr uint kMostCacheUpdates = 131072;  ///< Cells per turn that get new light
	static constexpr uint kProbeSeconds = 2;           ///< After which an unused probe is released, up to one less
	static constexpr float kCacheClock = 1024.0f;      ///< Steps per second. Mirrors CACHE_CLOCK in RadianceCache.hlsli
	static constexpr uint kCacheSeconds = 8;           ///< After which a tile is released that no ray hits, up to one less
	static constexpr uint kCounters = 64;              ///< Of one frame. Mirrors SET in ScheduleProbesCS.hlsl
	static constexpr uint kHarmonicWords = 37;         ///< Per probe. Mirrors HARMONIC_WORDS in Harmonics.hlsli
	static constexpr uint kCubeMips = 6;               ///< Mips of the filtered sky and the far field. LAST_CUBE_MIP in FarField.hlsli is one less
	static constexpr uint kFarFieldSide = 32;
	static constexpr DirectX::XMUINT3 kVolume{ 32, 20, 32 };  ///< Cells of the light volume. Mirrors VOLUME_COUNTS in Common.hlsli

	/** @brief Mirrors RTGICB in Common.hlsli */
	struct alignas(16) Constants
	{
		float3 gridEye;
		float spacing;
		std::array<DirectX::XMINT4, kGrids> gridBases;
		float3 rainSource;
		float updateBudget;
		DirectX::XMINT3 nearCorner;
		uint oldestCacheUse;
		uint frame;
		uint restart;
		DirectX::XMUINT2 dimensions;
		uint blocksX;
		float hysteresis;
		float normalBias;
		float viewBias;
		float minFrontfaceDistance;
		float skyScale;
		uint multiBounce;
		uint debugView;
		uint sunMode;
		float skylightLeaking;
		float bounceExponent;
		uint gameLight;
		float frameTime;
		uint oldestProbeUse;
		uint cacheTime;
		uint skyFace;
		float effectsWeight;
		uint reflectionParallax;
		float fineBudget;
		float turnTime;
		uint turn;
		float3 pad;
	};
	STATIC_ASSERT_ALIGNAS_16(Constants);

	/** @brief Grid constants for the game's shaders. Mirrors Common.hlsli */
	struct ForwardGrid
	{
		float3 gridEye;
		float spacing;
		std::array<DirectX::XMINT4, kGrids> gridBases;
		uint ready;
		float normalBias;
		float viewBias;
		uint bouncedSun;
		uint diffuse;
		uint reflections;
		uint waterReflections;
		std::array<float4, 3> volumeClip;
		uint reflectionParallax;
	};

	enum Kernel : uint
	{
		kBake,
		kBakeLandscape,
		kPoseTriangles,
		kRefitNodes,
		kReset,
		kPurgeCache,
		kRequestNear,
		kPlace,
		kSchedule,
		kSettle,
		kTrace,
		kLightCache,
		kUpdateCache,
		kResolveRays,
		kBlendIrradiance,
		kBlendDistance,
		kBlendRadiance,
		kFitRadiance,
		kAssignFine,
		kBlendFine,
		kFilterFine,
		kMove,
		kFilterSky,
		kFarField,
		kSelectBlocks,
		kGatherBlocks,
		kUpscale,
		kGatherMissed,
		kGatherVolume,
		kSelectMirrors,
		kSelectWater,
		kMirrorDepth,
		kFollowMirrors,
		kFollowWater,
		kBlurMirrors,
		kBlurMirrorsDown,
		kUpscaleMirrors,
		kCompositeWater,
		kOcclusionPrepass,
		kOcclusion,
		kOcclusionFilter,
		kDebug,
		kKernelCount
	};

	ID3D11ComputeShader* GetShader(Kernel a_kernel);
	/** @brief The work for a set of probes, a frame for each part. Most of its time is the wait for the slowest ray or cell, however many there are. */
	enum Phase : uint
	{
		kTracing,   ///< Chooses the probes and follows their rays
		kLighting,  ///< Lights what the rays have hit
		kStoring,   ///< Adds that to the probes
		kPhases
	};
	/** @brief Whether this frame does a phase. */
	bool Does(Phase a_phase) const { return wholeTurn || phase == a_phase; }
	/** @brief Follows the camera with the grid, and decides whether all probes must start again. */
	void Schedule();
	void MoveGrids();
	/** @brief Whether time or weather jumped since the last frame, as by waiting or sleeping. */
	bool LightLeapt();
	void KeepCamera();
	using SetViews = decltype(&ID3D11DeviceContext::PSSetShaderResources);
	/** @brief Binds the probe views of Forward.hlsli to the shader stage of a_set, or unbinds them. */
	void BindProbes(SetViews a_set, bool a_bind);
	void BindForward();
	void UnbindForward();
	/** @brief Bakes the colours of the scene again when a setting that affects them has changed. */
	void WatchColors();
	/** @brief Settings::InteriorSun, or 0 where the game has shadows for the directional light. */
	uint InteriorSun() const;
	void UpdateForward(const float3& a_eye);
	void UpdateSky();
	void UpdateConstants();
	/** @brief Assigns probes to what is on screen, and does the current Phase of the work for some of them. */
	void UpdateProbes();
	void TraceProbes();
	/** @brief Finds the light around what the probes' rays have hit, and adds it to them. */
	void LightCache();
	void StoreProbes();
	/** @brief Empties the radiance cache. */
	void ClearCache();
	/** @brief Notes in which frame a second begins. */
	/// Seconds since the last frame. Long frames, as after loading, do not count in full
	static float FrameTime();
	void CountSeconds(float a_passed);
	void FilterSky();
	void UpdateFarField();
	void GatherScreen();
	/** @brief Whether the shaders for the reflections of water or of smooth surfaces are ready. */
	bool CanReflect(bool a_water);
	/// Runs the game's screen space reflection pass while the reflections of water need it, even if the player has turned it off
	void KeepReflectionPass(bool a_needed);
	/** @brief Finds reflections on the screen shown by the views at kDepthView, kColorView and kReflectorView, and else in the probes. Adds those of surfaces to the scene, and leaves those of water to CompositeWater. */
	void Reflect(bool a_water);
	/** @brief Whether RTGI's own ambient occlusion has all it needs, or may have once its shaders are compiled. */
	bool HasOcclusion();
	void DrawOcclusion();
	void CreateResources();
	/** @brief Gives back what CreateResources has created before it failed. */
	void ReleaseResources();
	void CreatePackedDepth(uint a_width, uint a_height);
	void BindFrame();
	void Unbind();
	void Run(Kernel a_kernel, const char* a_name, uint a_x, uint a_y = 1, uint a_z = 1);
	void RunIndirect(Kernel a_kernel, const char* a_name, ID3D11Buffer* a_arguments, uint a_offset = 0);
	/** @brief Copies the probe counters for the CPU, and reads an earlier copy once the GPU is done with it. */
	void ReadStatistics();
	void LogStatistics();
	void UseGameOcclusion(bool a_use);
	/** @brief What keeps RTGI from working. The game's own ambient light then stays. */
	enum class Problem
	{
		kNone,
		kLights,
		kCard,
		kMemory,
		kCompiling,
		kShaders
	};
	Problem FindProblem();
	/** @brief Runs work that grows the buffers of the scene. If one cannot be created, RTGI switches off for the session. */
	bool GuardScene(const std::function<void()>& a_work);
	/** @brief Whether the settings leave anything for the probes to do. */
	bool SwitchedOn() const { return settings.DiffuseLight || settings.Reflections; }

	Problem problem = Problem::kCompiling;
	bool formatsSupported = false;
	bool outOfMemory = false;           ///< A buffer of the scene could not be created. Stays set, as the scene is incomplete from then on
	std::optional<bool> gameOcclusion;  ///< The game's own setting while its ambient occlusion is switched off
	std::uint64_t fixedBytes = 0;       ///< Video memory of the larger buffers and textures below
	enum class ShaderState
	{
		kNone,
		kCompiling,
		kReady,
		kFailed
	};
	/** @brief A compute shader that the shader cache's threads compile. */
	struct Shader
	{
		winrt::com_ptr<ID3D11ComputeShader> program;   ///< Only used by the render thread
		winrt::com_ptr<ID3D11ComputeShader> finished;  ///< Replaces program at the next use
		ShaderState state = ShaderState::kNone;
		uint request = 0;  ///< Results of older requests are dropped
	};
	/** @brief Releases all shaders, so that their next use compiles them again. Only for the render thread. */
	void ReleaseShaders();

	std::array<Shader, kKernelCount> shaders;
	std::atomic_bool clearRequested = false;
	std::mutex shaderMutex;                      ///< Guards all of shaders but program
	RTGIScene::SceneTracker* tracker = nullptr;  ///< Never destroyed: when the game exits, its objects can no longer be released
	winrt::com_ptr<ID3D11SamplerState> clampSampler, wrapSampler, borderSampler;
	std::unique_ptr<ConstantBuffer> constantBuffer;
	winrt::com_ptr<ID3D11Buffer> worldCamera;  ///< Copy of the game's per frame constants while drawing the world
	std::unique_ptr<StructuredBuffer> forwardGrid, lightCells;
	RTGIScene::LightGrid lightGrid;
	std::unique_ptr<StructuredBuffer> rayDirections, rays, traceList, probeUse, probeInfo, probeOffset, probeCell, probeAge, freeProbes, probeCounts, requests;
	std::unique_ptr<StructuredBuffer> blockPixels, blockSamples, missedPixels, mirrorAreas, debugCounts;
	std::unique_ptr<StructuredBuffer> cacheSlots, cacheFree, cacheDirect, cacheIndirect, cacheState, cacheUpdates, cacheLit, rayCells, shownRays;
	std::unique_ptr<Buffer> traceArguments, requestArguments, missedArguments, areaArguments, cacheArguments, probeTable;
	std::unique_ptr<Texture2D> irradianceAtlas, distanceAtlas, radianceAtlas, reachAtlas, irradianceTexture, mirrorDepth, mirrorSamples, waterWaves, waterRanges;
	std::unique_ptr<Texture2D> mirrorPixels;                                             ///< Which pixels of the areas have a ray
	std::unique_ptr<Texture2D> blurredRows;                                              ///< Between the two runs of BlurMirrorsCS
	std::array<std::unique_ptr<Texture2D>, 2> blurredMirrors, mirrorReach, mirrorTrend;  ///< Of this frame and the last
	uint mirrorTurn = 0;                                                                 ///< Which of them are of this frame
	uint mirrorFrame = 0;                                                                ///< In which they were last made
	std::pair<uint, uint> mirrorSize{};                                                  ///< Of the screen then, in groups
	std::unique_ptr<StructuredBuffer> fineOwners, fineUse, fineCounts;                   ///< See AssignFineCS.hlsl
	std::unique_ptr<Texture2D> fineRadiance, fineReach;                                  ///< The sharp maps
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kFineMips - 1> fineRadianceMips, fineReachMips;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 2> sharpestMips;               ///< The first mip of each alone, which the others are made from
	std::unique_ptr<StructuredBuffer> probeHarmonics, harmonicLobes, harmonicSolution;  ///< See Harmonics.hlsli and FitRadianceCS.hlsl
	std::unique_ptr<Texture2D> skyTexture, filteredSky, farFieldTexture;
	std::unique_ptr<Texture3D> volumeLight;  ///< Light for effects, particles and water
	std::array<float4, 3> volumeClip{};      ///< See ForwardGrid. Zero if the last frame did not fill the volume
	std::unique_ptr<Texture2D> packedDepth, rawOcclusionTexture, occlusionTexture;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 8> packedDepthMips;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kMirrorDepthMips - 1> mirrorDepthMips;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kCubeMips> filteredSkyMips;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 6> skyFaces;  ///< Each face of skyTexture with all its mips
	winrt::com_ptr<ID3D11ShaderResourceView> occluderTable;
	winrt::com_ptr<ID3D11Buffer> probeReadback, matchReadback;
	bool probesPending = false, matchPending = false;  ///< The readback holds a copy that the CPU has not read yet
	bool statisticsWanted = false;                     ///< The debug section is open

	uint cacheTime = 0;                               ///< Clock of the radiance cache, in steps of 1 / kCacheClock seconds
	std::array<uint, kCacheSeconds> secondFrames{};   ///< The frame in which each of the last seconds began
	uint second = 0;                                  ///< Seconds in secondFrames so far
	float secondTime = 0.0f;                          ///< Since the last of them began
	std::uint64_t probeFrame = 0;                     ///< Counts the frames in which the probes are updated
	std::array<DirectX::XMINT4, kGrids> gridBases{};  ///< Lowest points of the grids
	DirectX::XMINT3 nearCorner{};
	float3 gridEye{};
	std::optional<std::array<float, 4>> bakedSettings;  ///< Settings of other features that the baked colours contain
	bool colorsStale = false;                           ///< They have changed since the last bake
	bool usesFine = false;                              ///< The sharp maps are updated and read
	bool forwardReady = false;                          ///< Whether forward shaders may use the probes
	bool probesStale = true;                            ///< All probes must be released
	uint restart = 0;                                   ///< Mirrors Restart in Common.hlsli
	Phase phase = kStoring;
	bool wholeTurn = false;  ///< This frame does all phases, as what is shown would else be outdated or missing
	uint jumpTurns = 0;      ///< Whole turns that are left since the camera has jumped
	uint turn = 0;           ///< Counts how often the phases have begun
	float turnTime = 0.0f;   ///< Seconds between the last two beginnings
	float sinceTurn = 0.0f;  ///< Seconds since the last one
	bool sceneSettled = false;
	/// Frames in which the whole sky is renewed after a jump, as the game redraws its cube map over several frames
	static constexpr uint kWholeSkyFrames = 12;
	uint wholeSky = kWholeSkyFrames;  ///< Such frames left
	bool reflectionPassKept = false;  ///< RTGI has turned the game's reflection pass on
	uint skyFace = 0;                 ///< The face of the sky to update in this frame
	bool wholeFarField = true;        ///< Whether all its faces are updated in the next frame
	bool hadSky = true;
	uint interiorSun = 0;  ///< InteriorSun() that the stored rays were traced with
	winrt::com_ptr<ID3D11RenderTargetView> waterWavesTarget;
	bool defersWater = false;     ///< Water leaves its reflection to CompositeWater
	bool waterDrawn = false;      ///< waterWaves waits for CompositeWater
	bool waterTraced = false;     ///< mirrorSamples holds the rays of water
	bool surfacesTraced = false;  ///< The deferred composite leaves out what rays add to smooth surfaces
	float lastHour = 0.0f;
	const RE::TESWeather* lastWeather = nullptr;
	std::atomic_bool resetRequested = false;
	std::atomic_bool restartProbes = false;
	uint logFrame = 0;
	uint heldCount = 0;                     ///< Probes in use. Statistics, like the next
	uint seenCount = 0;                     ///< Read by the screen
	std::array<uint, 13> fineStatistics{};  ///< The first counters of AssignFineCS.hlsl
	uint waitingCount = 0;                  ///< First in turn: just moved, or their light has jumped
	uint tracedCount = 0;                   ///< In one frame
	uint tileCount = 0;                     ///< Of the radiance cache, in use
	float rateSum = 0.0f;                   ///< Of the shares of the full rate that the probes update at
	std::array<uint, 4> matchCounts{};
};
