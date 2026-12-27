#pragma once

#include "Buffer.h"
#include "RTGI/LightGrid.h"
#include "RTGI/SceneTracker.h"

/**
 * @brief Global illumination and reflections from world space probes. Replaces the game's ambient light.
 *
 * Probes are placed on demand on a 2 m grid over the loaded cells, and on a 1 m grid around the camera that only the screen
 * uses. Compute shaders trace their rays against a BVH of the loaded world (see RTGIScene::SceneTracker), distant probes
 * less often. Diffuse light for opaque surfaces is gathered from the probes at up to two pixels per 8x8 block, then
 * upscaled. Reflections use the same probes for nearby surfaces and a filtered cube map for the sky, weighted by the sky
 * visibility stored in the probes.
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
				T("feature.rtgi.key_feature_4", "Follows weather and time of day, and reflects characters and loose objects"),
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
	/** @brief View depth of the surfaces that the occlusion was computed for. */
	ID3D11ShaderResourceView* GetOcclusionDepth() const { return packedDepth->srv.get(); }

	/** @brief Dynamic objects in reflections: linear light premultiplied by their share of the reflection, which is in alpha. */
	ID3D11ShaderResourceView* GetReflectedDynamic() const { return reflectedDynamic->srv.get(); }

	/** @brief Traces the dynamic objects reflected by water. Call right before the game draws its reflection pass, whose inputs it shares. */
	void ReflectInWater();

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
		float UpdateTime = 1.0f;       ///< Seconds in which nearby visible probes retrace all their rays
		float Hysteresis = 0.97f;      ///< Least share of its history a probe keeps per update. It grows while the light is stable
		float SkyIntensity = 1.0f;     ///< Multiplier for the sky in reflections, except those of water
		float DiffuseBoost = 1.5f;     ///< Colours that light bounces off are raised to the power of 1 / this
		uint GameAmbient = 1;          ///< Where the game's ambient light is added. 0: on surfaces and ray hits, 1: only on ray hits
		float AmbientInterior = 1.0f;  ///< Share of the game's ambient light that is added
		float AmbientExterior = 0.0f;  ///< The same for exteriors, where rays that reach the sky already bring this light
		uint InteriorSun = 1;          ///< Directional light of interiors without shadows for it. 0: on surfaces and ray hits, 1: only on ray hits, 2: only on ray hits, with traced shadows
		bool MultiBounce = true;
		bool ReflectDynamic = true;    ///< Trace characters and loose objects for water and shiny surfaces
		bool AmbientOcclusion = true;  ///< Contact shadows below the probe spacing, also applied to direct lights
		uint OcclusionQuality = 1;     ///< Index into kOcclusionSamples
		float NormalBias = 0.1f;       ///< Metres
		float ViewBias = 0.3f;         ///< Metres
		float SurfaceDistance = 0.3f;  ///< Metres. Probes closer to a surface move away
		uint DebugView = 0;
		bool LogStatistics = false;
	} settings;

private:
	// Many of these are repeated by the shaders. Mirrors Common.hlsli
	static constexpr DirectX::XMINT3 kRing{ 256, 256, 128 };  ///< Table size in grid points, powers of two: the moving window wraps around in it
	static const DirectX::XMINT3 kGridCounts;                 ///< Points of the moving window
	static constexpr uint kRingPlaces = kRing.x * kRing.y * kRing.z;
	static constexpr int kFineSide = 32;                                              ///< Fine grid points per side, a power of two, at half the spacing
	static constexpr uint kPlaces = kRingPlaces + kFineSide * kFineSide * kFineSide;  ///< Table entries of both grids
	static constexpr uint kProbes = 16384;                                            ///< Pool size
	static constexpr uint kTilesAcross = 128;                                         ///< Probes per atlas row
	static constexpr DirectX::XMINT3 kNearHalf{ 8, 8, 4 };                            ///< Half size of the box of grid points around the camera that always gets probes
	static constexpr float kFullRateDistance = 16.0f;                                 ///< Metres. Beyond this, the update interval grows in proportion to the distance
	static constexpr uint kMaxRequests = 8192;                                        ///< Probe requests per frame, for the screen and for the rays each
	static constexpr uint kRequestFilter = 65536;
	static constexpr uint kMostChanges = 4 * kProbes;  ///< Table changes per upload
	static constexpr uint kFadedIn = 15;
	static constexpr uint kFadeStep = 5;               ///< Per update of a coarse probe, out of kFadedIn. Short, as the ambient light that fills in may be much brighter than the probes
	static constexpr std::uint16_t kResting = 0xFFFF;  ///< Table entry of a point whose probe was inside geometry or in mid-air
	static constexpr double kRestTime = 10.0;          ///< Seconds until a resting point is tested again. Doubles with every failed test, up to the last of kRests
	static constexpr uint kRests = 5;                  ///< Number of different intervals
	static constexpr uint kTrials = 16;                ///< Resting points tested per frame
	static constexpr uint kRoomForRays = 8;            ///< Interval in frames at which probes are freed for the rays' requests
	static constexpr uint kRaysPerProbe = 256;
	static constexpr uint kFirstRays = 64;           ///< Traced by a new probe in its first frame
	static constexpr uint kSliceRays = 8;            ///< Traced per update after that
	static constexpr uint kFirstBudget = 100000;     ///< Rays per frame for new probes
	static constexpr uint kMaxEvents = 2 * kProbes;  ///< At most two per probe and frame
	static constexpr float kLightingRate = 0.5f;     ///< Update rate of probes that are not visible but light visible ones
	static constexpr float kOffscreenRate = 0.25f;   ///< Update rate of all other probes
	static constexpr float kLeftRate = 0.0625f;      ///< Update rate of probes away from the camera that were visible before, as the probes that light them may be gone and faster updates would make them drift. Also of those near the camera that nothing ever read
	static constexpr uint kUnknownFrames = 24;       ///< New probes count as visible for this long, until the first readback
	static constexpr double kTurnBackTime = 60.0;    ///< Seconds that probes stay reserved after leaving the screen, if the pool allows
	static constexpr uint kReadbacks = 4;
	static constexpr uint kCubeMips = 6;  ///< Mips of the filtered sky and the far field. LAST_CUBE_MIP in FarField.hlsli is one less
	static constexpr uint kFarFieldSide = 32;
	static constexpr uint kArrivalBudget = 4;  ///< Multiplier for kFirstBudget after a cell change, a jump of the light, or while a quarter of all probes wait

	/** @brief Mirrors RTGICB in Common.hlsli */
	struct alignas(16) Constants
	{
		float3 gridEye;
		float spacing;
		DirectX::XMINT3 gridBase;
		uint fadeStep;
		DirectX::XMINT3 gridCounts;
		uint fullCount;
		uint sliceCount;
		uint frame;
		DirectX::XMUINT2 dimensions;
		uint blocksX;
		float hysteresis;
		float normalBias;
		float viewBias;
		float3 rainSource;
		float skyScale;
		DirectX::XMINT3 fineBase;
		uint multiBounce;
		uint debugView;
		float surfaceAmbient;
		float minFrontfaceDistance;
		uint sunMode;
		float hitAmbient;
		float bounceExponent;
		uint gameLight;
		float longestHistory;
	};
	STATIC_ASSERT_ALIGNAS_16(Constants);

	/** @brief Grid constants for the game's shaders. Mirrors Common.hlsli */
	struct ForwardGrid
	{
		float3 gridEye;
		float spacing;
		DirectX::XMINT3 gridBase;
		uint ready;
		DirectX::XMINT3 gridCounts;
		float normalBias;
		float viewBias;
		DirectX::XMINT3 fineBase;
		float surfaceAmbient;
		uint bouncedSun;
		uint diffuse;
		uint reflections;
	};

	enum Kernel : uint
	{
		kBake,
		kBakeLandscape,
		kPoseTriangles,
		kRefitNodes,
		kUpdateTable,
		kReset,
		kListRays,
		kTrace,
		kBlendIrradiance,
		kBlendDistance,
		kBlendRadiance,
		kPlace,
		kFilterSky,
		kFarField,
		kSelectBlocks,
		kGatherBlocks,
		kUpscale,
		kGatherMissed,
		kTraceDynamic,
		kShadeDynamic,
		kTraceWaterDynamic,
		kShadeWaterDynamic,
		kOcclusionPrepass,
		kOcclusion,
		kOcclusionFilter,
		kDebug,
		kKernelCount
	};

	struct TraceEntry
	{
		uint probe;  ///< Probe index | slice << 24
		uint cycle;
	};

	/** @brief A grid point of the coarse or the fine grid. */
	struct GridPoint
	{
		DirectX::XMINT3 coord{};
		bool fine = false;
	};

	/** @brief CPU state of a probe. */
	struct ProbeState
	{
		GridPoint point;             ///< Grid point it is assigned to
		uint traces = 0;             ///< Next slice to trace: cycle * slices per cycle + slice. New probes start in the current cycle
		std::uint64_t resetAt = 0;   ///< Schedule frame of its last assignment
		std::uint64_t seenAt = 0;    ///< Schedule frame in which the screen last used it
		double leftAt = 0.0;         ///< Clock at that time
		std::uint64_t lightsAt = 0;  ///< Schedule frame in which a visible probe's ray last used it
		float due = 0.0f;            ///< Accumulated update rate. An update is due at 1
		bool held = false;           ///< Assigned to a grid point
		bool lit = false;            ///< Traced since its assignment
		bool pending = false;        ///< Queued for a full trace
		bool inactive = false;       ///< Inside geometry or far from every surface
		std::uint8_t trial = 0;      ///< Number of this test of a resting point, 0 for regular probes. The point stays kResting until it passes
		std::uint64_t tracedAt = 0;  ///< Schedule frame of its last full trace
	};

	ID3D11ComputeShader* GetShader(Kernel a_kernel);
	void Schedule();
	void Queue(uint a_probe);
	void ReadEvents();
	void ReadUse();
	void MoveGrid();
	/** @brief Requests a probe for a grid point that has none. */
	void Ask(const GridPoint& a_point);
	/** @brief Assigns probes to the requested grid points, reusing ones that are no longer needed. */
	void PlaceRequested();
	/** @brief Releases dispensable probes until a_count are free, if possible. */
	void MakeRoom(std::size_t a_count, bool a_forScreen);
	void Hold(const GridPoint& a_point, uint a_trial = 0);
	std::size_t RestingCount() const;
	void Release(uint a_probe);
	/** @brief Table index of a grid point. */
	static uint PlaceOf(const GridPoint& a_point);
	/** @brief Whether time or weather jumped since the last frame, as by waiting or sleeping. */
	bool LightLeapt();
	/** @brief Releases inactive probes and marks their points as resting, and tests some resting points again. */
	void Rest();
	void ReleaseAll();
	/** @brief Distance from the camera to a probe's grid point, in game units. */
	float EyeDistance(const ProbeState& a_probe) const;
	/** @brief Update rate by distance, 1 near the camera. */
	float DistanceRate(const ProbeState& a_probe) const;
	/** @brief Whether rays of visible probes recently used this probe. */
	bool LightsSeen(const ProbeState& a_probe) const;
	/** @brief Releases the probes outside a grid's window. */
	void LeaveBehind(bool a_fine);
	bool InWindow(const GridPoint& a_point) const;
	bool NearEye(const GridPoint& a_point) const;
	void KeepCamera();
	using SetViews = decltype(&ID3D11DeviceContext::PSSetShaderResources);
	/** @brief Binds the probe views of Forward.hlsli to the shader stage of a_set, or unbinds them. */
	void BindProbes(SetViews a_set, bool a_bind);
	void BindForward();
	void UnbindForward();
	/** @brief Share of the game's ambient light that ray hits get. */
	float HitAmbient() const;
	/** @brief Share of the game's ambient light that surfaces on screen get. */
	float SurfaceAmbient() const;
	/** @brief Bakes the colours of the scene again when a setting that affects them has changed and then stayed the same for some frames. */
	void WatchColors();
	/** @brief Settings::InteriorSun, or 0 where the game has shadows for the directional light. */
	uint InteriorSun() const;
	void UpdateForward(const float3& a_eye);
	void UpdateSky();
	void UpdateConstants();
	void UpdateProbes();
	void FilterSky();
	void UpdateFarField();
	void GatherScreen();
	/** @brief Traces and shades the dynamic objects for the reflective pixels bound at kReflectorView, or for water. */
	void ReflectDynamic(bool a_water);
	void ClearDynamic();
	void DrawOcclusion();
	void CreatePackedDepth(uint a_width, uint a_height);
	void BindFrame();
	void Unbind();
	void Run(Kernel a_kernel, const char* a_name, uint a_x, uint a_y = 1, uint a_z = 1);
	void RunIndirect(Kernel a_kernel, const char* a_name, ID3D11Buffer* a_arguments);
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
	/** @brief Whether dynamic objects are traced for reflections. */
	bool ReflectsDynamic() const { return settings.Reflections && settings.ReflectDynamic; }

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
	std::mutex shaderMutex;     ///< Guards all of shaders but program
	uint occlusionQuality = 0;  ///< Quality that the occlusion shader is compiled for
	std::unique_ptr<RTGIScene::SceneTracker> tracker;
	winrt::com_ptr<ID3D11SamplerState> clampSampler, wrapSampler, borderSampler;
	std::unique_ptr<ConstantBuffer> constantBuffer;
	winrt::com_ptr<ID3D11Buffer> worldCamera;  ///< Copy of the game's per frame constants while drawing the world
	std::unique_ptr<StructuredBuffer> traceListBuffer, resetListBuffer, forwardGrid, lightCells;
	RTGIScene::LightGrid lightGrid;
	std::unique_ptr<StructuredBuffer> rays, previousRays, rayTable, probeUse, probeInfo, probeData, probeVariability, probeCell, requests, tableChanges, events;
	std::unique_ptr<StructuredBuffer> blockPixels, blockSamples, missedPixels, dynamicHits, debugCounts;
	std::unique_ptr<Buffer> missedArguments, dynamicArguments, probeTable;
	std::unique_ptr<Texture2D> irradianceAtlas, irradianceSum, broadAtlas, broadSum, distanceAtlas, distanceSum, radianceAtlas, irradianceTexture, reflectedDynamic;
	std::unique_ptr<Texture2D> skyTexture, filteredSky, farFieldTexture;
	std::unique_ptr<Texture2D> packedDepth, rawOcclusionTexture, occlusionTexture;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 8> packedDepthMips;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kCubeMips> filteredSkyMips;
	winrt::com_ptr<ID3D11ShaderResourceView> occluderTable;
	std::array<winrt::com_ptr<ID3D11Buffer>, kReadbacks> eventReadbacks, useReadbacks, requestReadbacks, countReadbacks;
	std::array<std::uint64_t, kReadbacks> eventFrames{}, requestFrames{};

	std::vector<ProbeState> probes;
	std::vector<uint> pending;
	std::vector<TraceEntry> traceList;
	std::vector<DirectX::XMUINT2> resetList, changeList;
	std::vector<std::uint16_t> table;                                      ///< Per grid point: probe index + 1, 0 for none, or kResting
	std::array<std::deque<std::pair<GridPoint, double>>, kRests> resting;  ///< Resting points and the time of their last test, by number of tests
	double clock = 0.0;                                                    ///< Seconds
	std::vector<uint> freeProbes;
	std::vector<uint> changedPlaces;
	std::vector<GridPoint> requested;
	std::vector<bool> isRequested;  ///< Per grid point
	DirectX::XMINT3 gridBase{}, fineBase{}, nearCorner{};
	std::uint64_t gridMovedAt = 0;  ///< Schedule frame
	float3 gridEye{};
	std::optional<std::array<float, 7>> bakedSettings;  ///< Settings of other features that the baked colours contain
	uint bakedSettingsRest = 0;                         ///< Frames until a change of them is applied
	bool forwardReady = false;                          ///< Whether forward shaders may use the probes
	bool gridPlaced = false;
	bool nearStale = true;    ///< The points around the camera must be requested again
	bool tableStale = true;   ///< The GPU table must be cleared
	bool raysListed = false;  ///< rayTable is written
	bool sceneSettled = false;
	bool arriving = true;
	bool skyFiltered = false;  ///< All mips of the filtered sky have been written once
	uint skyFrame = 0;         ///< Selects the mip to update. scheduleFrame stands still while RTGI does not work
	bool skyHidden = false;
	uint interiorSun = 0;         ///< InteriorSun() that the stored rays were traced with
	bool dynamicShown = true;     ///< reflectedDynamic must be cleared before use
	std::uint64_t relightAt = 0;  ///< Schedule frame in which the current relight round began
	uint relightRounds = 0;       ///< Full traces of all probes left after a jump in time or weather
	float lastHour = 0.0f;
	const RE::TESWeather* lastWeather = nullptr;
	bool firstLight = true;       ///< Probes of a new cell are not all traced yet. Until then the game's ambient light is used
	std::uint64_t arrivedAt = 0;  ///< Schedule frame
	std::atomic_bool resetRequested = false;
	std::atomic_bool restartProbes = false;
	uint logFrame = 0;
	uint fullCount = 0, sliceCount = 0;
	float frameTime = 1.0f / 60.0f;  ///< In seconds, smoothed
	double slicesTraced = 0.0;       ///< Per nearby visible probe since the start
	uint eventCount = 0;
	uint seenCount = 0;
	uint litCount = 0;  ///< Not visible, but lighting visible probes
	uint heldCount = 0;
	uint deniedCount = 0;  ///< Screen requests that got no probe
	uint deniedRayCount = 0;
	std::uint64_t scheduleFrame = 0;
	std::array<uint, 4> matchCounts{};
};
