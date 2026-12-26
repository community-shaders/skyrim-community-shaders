#pragma once

#include "Buffer.h"
#include "RTGI/LightGrid.h"
#include "RTGI/SceneTracker.h"

/**
 * @brief Global illumination and reflections from world space probes, in place of the game's ambient light.
 *
 * Probes stand on a grid over the loaded cells, wherever the screen or the rays need them, and on one twice as fine around
 * the camera, for the screen alone. Their rays are traced in compute shaders against a hierarchy of the loaded world (see
 * RTGIScene::SceneTracker), those far away less often, and the screen gathers the probes around each pixel. Reflections
 * take the light of nearby surfaces from the same probes, and that of the sky from a filtered cube map, by how much of it
 * the probes have in sight.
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
				T("feature.rtgi.key_feature_3", "A fixed number of rays a frame, on any DirectX 11 graphics card"),
				T("feature.rtgi.key_feature_4", "Follows doors, moving objects, weather and time of day"),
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

	/** @brief Follows the scene, traces this frame's probes and gathers them for the screen. */
	void DrawIrradiance();
	/** @brief Shows the chosen debug view in place of the scene. Call once the whole world is drawn. */
	void DrawDebugView();
	/** @brief Each pixel's mean incoming radiance, linear. */
	ID3D11ShaderResourceView* GetIrradiance() const { return irradianceTexture->srv.get(); }
	/** @brief The way each pixel's light can come in past nearby surfaces, and in alpha how much of it does. */
	ID3D11ShaderResourceView* GetOcclusion() const { return occlusionTexture->srv.get(); }

	/** @brief What surrounds the camera, as a cube map: light but for the sky's, and in alpha the share of the sky. */
	ID3D11ShaderResourceView* GetSurroundings() const { return surroundingsTexture->srv.get(); }
	/** @brief Gives compute shaders what the game's own shaders gather the probes with, or takes it away. */
	void BindCompute(bool a_bind);
	/** @brief Takes in where the lights are, relative to the camera, and how far they reach. */
	void PlaceLights(std::span<const RTGIScene::LightGrid::Sphere> a_lights);

	struct Settings
	{
		float UpdateTime = 1.0f;        ///< Seconds until every probe near the camera and in view has traced all its rays anew
		float Hysteresis = 0.97f;       ///< Share of its past a probe keeps a frame
		float SkyIntensity = 1.0f;      ///< Times the sky's light in reflections
		float MinLightInterior = 0.0f;  ///< What is seen gets at least this share of the game's ambient light
		float MinLightExterior = 0.0f;
		bool MultiBounce = true;
		bool AmbientOcclusion = true;  ///< Contact shadows finer than the probes, for every light
		uint OcclusionQuality = 1;     ///< Low, normal or high: the samples a pixel takes
		float NormalBias = 0.1f;       ///< Metres
		float ViewBias = 0.3f;         ///< Metres
		float SurfaceDistance = 0.3f;  ///< Metres probes keep from surfaces
		uint DebugView = 0;
		bool LogStatistics = false;
	} settings;

private:
	static constexpr int kLoadedCells = 5;                    ///< The grid covers a side, around the camera's own
	static constexpr DirectX::XMINT3 kRing{ 256, 256, 128 };  ///< Points the table holds, powers of two: the window is stored in a ring
	static constexpr uint kRingPlaces = kRing.x * kRing.y * kRing.z;
	static constexpr int kFineSide = 32;                                              ///< Points a side of the fine grid around the camera, a power of two. They are half as far apart
	static constexpr uint kPlaces = kRingPlaces + kFineSide * kFineSide * kFineSide;  ///< Of both grids in the table
	static constexpr uint kProbes = 16384;                                            ///< In the pool
	static constexpr uint kTilesAcross = 128;                                         ///< Of the pool in an atlas
	static constexpr DirectX::XMINT3 kNearHalf{ 8, 8, 4 };                            ///< Points around the camera that ask for a probe by themselves, for what the screen's depth does not show
	static constexpr float kFullRateDistance = 16.0f;                                 ///< Metres. The time between a probe's updates doubles with every doubling of its distance beyond
	static constexpr uint kMaxRequests = 8192;                                        ///< Points a frame may ask for: as many for the screen as for the rays
	static constexpr uint kRequestFilter = 65536;
	static constexpr uint kMostChanges = 4 * kProbes;  ///< Of the table that are uploaded at a time
	static constexpr uint kFadedIn = 15;
	static constexpr uint kFadeStep = 5;               ///< In a few updates: until then the light from beyond shows, which may be far brighter
	static constexpr std::uint16_t kResting = 0xFFFF;  ///< In the table: a probe could not answer there
	static constexpr double kRestTime = 10.0;          ///< Seconds until such a point is tried again, in case what is around it changed. Twice as long after each try in vain
	static constexpr uint kRests = 5;                  ///< After this many the time grows no more
	static constexpr uint kTrials = 16;                ///< Points tried again a frame
	static constexpr uint kRoomForRays = 8;            ///< Frames between those that make room for what is not on the screen
	static constexpr uint kRaysPerProbe = 256;
	static constexpr uint kFirstRays = 64;           ///< A new probe starts with, all in one frame
	static constexpr uint kSliceRays = 8;            ///< It traces at a time from then on
	static constexpr uint kFirstBudget = 100000;     ///< Rays a frame for new probes
	static constexpr uint kMaxEvents = 2 * kProbes;  ///< A probe reports twice a frame at most
	static constexpr float kLightingRate = 0.5f;     ///< Share of their updates probes take that only light what is on the screen
	static constexpr float kOffscreenRate = 0.25f;   ///< And those that do not even that
	static constexpr float kLeftRate = 0.0625f;      ///< And those the screen has turned from: what lights them may be gone, and their light would drift
	static constexpr uint kUnknownFrames = 24;       ///< Until the screen has said whether it sees a new one
	static constexpr double kTurnBackTime = 60.0;    ///< Seconds that what the screen has turned from is kept, where there is room
	static constexpr uint kReadbacks = 4;
	static constexpr uint kCubeMips = 6;
	static constexpr uint kSurroundingsSide = 32;
	static constexpr uint kArrivalBudget = 4;  ///< Times that until a new place is lit

	struct alignas(16) Constants
	{
		float3 gridEye;
		float spacing;
		DirectX::XMINT3 gridBase;
		uint fadeStep;
		DirectX::XMINT3 gridCounts;
		uint fullCount;
		uint sliceCount;
		uint sliceRays;
		uint sliceStride;
		uint frame;
		DirectX::XMUINT2 dimensions;
		uint blocksX;
		float hysteresis;
		float distanceSharpness;
		float normalBias;
		float viewBias;
		float minFrontfaceDistance;
		float brightnessThreshold;
		float variabilityThreshold;
		float variabilityScale;
		float variabilityRate;
		float3 rainSource;
		float skyScale;
		DirectX::XMINT3 fineBase;
		uint multiBounce;
		uint debugView;
		float minLight;
		uint pad[2];
	};
	STATIC_ASSERT_ALIGNAS_16(Constants);

	/** @brief What the game's own shaders need to gather the probes. */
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
		float minLight;
	};

	enum Kernel : uint
	{
		kBake,
		kBakeLandscape,
		kBakeCoverage,
		kUpdateTable,
		kReset,
		kTrace,
		kBlendIrradiance,
		kBlendDistance,
		kBlendRadiance,
		kPlace,
		kFilterSky,
		kSurroundings,
		kSelectBlocks,
		kGatherBlocks,
		kUpscale,
		kGatherMissed,
		kOcclusionPrepass,
		kOcclusion,
		kOcclusionFilter,
		kDebug,
		kKernelCount
	};

	struct TraceEntry
	{
		uint probe;  ///< With the slice above its 24 bits
		uint cycle;
	};

	/** @brief A point of one of the two grids. */
	struct GridPoint
	{
		DirectX::XMINT3 coord{};
		bool fine = false;
	};

	/** @brief What the CPU knows of a probe. */
	struct ProbeState
	{
		GridPoint point;             ///< It stands for
		uint traces = 0;             ///< Slices traced
		std::uint64_t resetAt = 0;   ///< Schedule frame it last started again
		std::uint64_t seenAt = 0;    ///< Schedule frame it was last on the screen
		double leftAt = 0.0;         ///< Seconds at that time
		std::uint64_t lightsAt = 0;  ///< And last lit what those on the screen see
		float due = 0.0f;            ///< Part of its next slice that has come due
		bool held = false;           ///< Stands for a grid point
		bool lit = false;            ///< Traced since it was placed
		bool pending = false;        ///< All its rays are due
		bool inactive = false;       ///< Found that it cannot answer
		std::uint8_t trial = 0;      ///< Which try this is of a point at rest, which the table says until it is found to answer
		std::uint64_t tracedAt = 0;  ///< Schedule frame of its last full trace
	};

	ID3D11ComputeShader* GetShader(Kernel a_kernel);
	void Schedule();
	void Queue(uint a_probe);
	void ReadEvents();
	void ReadUse();
	void MoveGrid();
	/** @brief Gives every point asked for a probe, from those that are free or have long not been needed. */
	void PlaceRequested();
	/** @brief Lets go of probes until so many are free, or none can be spared. */
	void MakeRoom(std::size_t a_count, bool a_forScreen);
	void Hold(const GridPoint& a_point, uint a_trial = 0);
	std::size_t RestingCount() const;
	void Release(uint a_probe);
	/** @brief Where the table keeps a point. */
	static uint PlaceOf(const GridPoint& a_point);
	/** @brief Whether the light changed at once since the last frame, as by waiting, sleeping or a weather that is set. */
	bool LightLeapt();
	/** @brief Takes the probes off the points where they cannot answer, and tries some of those again. */
	void Rest();
	void ReleaseAll();
	/** @brief How often a probe updates against one near the camera, by its distance alone. */
	float DistanceRate(const ProbeState& a_probe) const;
	/** @brief Whether a probe lights what those on the screen see. */
	bool LightsSeen(const ProbeState& a_probe) const;
	/** @brief Lets go of what has left the window of a grid. */
	void LeaveBehind(bool a_fine);
	bool InWindow(const GridPoint& a_point) const;
	bool NearEye(const GridPoint& a_point) const;
	void KeepCamera();
	void BindForward();
	void UnbindForward();
	/** @brief What the screen shows at least here, as a share of the game's ambient light. */
	float MinLight() const;
	void UpdateForward(const float3& a_eye);
	void UpdateSky();
	void UpdateConstants();
	void UpdateProbes();
	void UpdateCubes();
	void GatherScreen();
	void DrawOcclusion();
	void CreatePackedDepth(uint a_width, uint a_height);
	void BindFrame();
	void Unbind();
	void Run(Kernel a_kernel, const char* a_name, uint a_x, uint a_y = 1, uint a_z = 1);
	void RunIndirect(Kernel a_kernel, const char* a_name, ID3D11Buffer* a_arguments);
	void LogStatistics();

	std::array<winrt::com_ptr<ID3D11ComputeShader>, kKernelCount> shaders;
	uint occlusionQuality = 0;  ///< The occlusion shader is compiled for
	std::unique_ptr<RTGIScene::SceneTracker> tracker;
	winrt::com_ptr<ID3D11SamplerState> clampSampler, wrapSampler, borderSampler;
	std::unique_ptr<ConstantBuffer> constantBuffer;
	winrt::com_ptr<ID3D11Buffer> worldCamera;  ///< The game's frame constants as the world was lit
	std::unique_ptr<StructuredBuffer> traceListBuffer, resetListBuffer, forwardGrid, lightCells;
	RTGIScene::LightGrid lightGrid;
	std::unique_ptr<StructuredBuffer> rays, previousRays, probeUse, probeInfo, probeData, probeVariability, probeCell, requests, tableChanges, events;
	std::unique_ptr<StructuredBuffer> blockPixels, blockSamples, missedPixels, debugCounts;
	std::unique_ptr<Buffer> missedArguments, probeTable;
	std::unique_ptr<Texture2D> irradianceAtlas, irradianceSum, broadAtlas, broadSum, distanceAtlas, distanceSum, radianceAtlas, radianceSum, radianceWeights, irradianceTexture;
	std::unique_ptr<Texture2D> skyTexture, filteredSky, surroundingsTexture;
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
	std::vector<std::uint16_t> table;                                      ///< For each point of the ring its probe, counted from 1, or 0, or kResting
	std::array<std::deque<std::pair<GridPoint, double>>, kRests> resting;  ///< The points at rest, and since when, by how often they were tried
	double clock = 0.0;                                                    ///< Seconds
	std::vector<uint> freeProbes;
	std::vector<uint> changedPlaces;
	std::vector<GridPoint> requested;
	DirectX::XMINT3 gridBase{}, gridCounts{}, fineBase{}, nearCorner{};
	std::uint64_t gridMovedAt = 0;  ///< Schedule frame
	float3 gridEye{};
	bool forwardReady = false;  ///< Whether the probes have light for the shaders of what is drawn
	bool gridPlaced = false;
	bool nearStale = true;   ///< The points around the camera are to be asked for
	bool tableStale = true;  ///< Holds nothing that counts
	bool sceneSettled = false;
	bool arriving = true;
	bool skyHidden = false;
	std::uint64_t relightAt = 0;  ///< Schedule frame the last of those rounds began
	uint relightRounds = 0;       ///< Times all probes are still to be traced anew at once, after a leap of the light
	float lastHour = 0.0f;
	const RE::TESWeather* lastWeather = nullptr;
	bool firstLight = true;       ///< Some probe of a new place has yet to be traced: the game's ambient light stays
	std::uint64_t arrivedAt = 0;  ///< Schedule frame
	std::atomic_bool resetRequested = false;
	std::atomic_bool restartProbes = false;
	uint logFrame = 0;
	uint fullCount = 0, sliceCount = 0;
	float frameTime = 1.0f / 60.0f;  ///< In seconds, smoothed
	double slicesTraced = 0.0;       ///< By each probe since the start
	uint eventCount = 0;
	uint seenCount = 0;
	uint litCount = 0;  ///< Not seen, but lighting what is
	uint heldCount = 0;
	uint deniedCount = 0;  ///< Points the screen asked for while no probe could be spared
	uint deniedRayCount = 0;
	std::uint64_t scheduleFrame = 0;
	std::array<uint, 4> matchCounts{};
};
