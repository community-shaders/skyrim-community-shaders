#pragma once

#include "Buffer.h"
#include "RTGI/SceneTracker.h"

/**
 * @brief Global illumination and reflections from world space probes, in place of the game's ambient light.
 *
 * Cascades of probes follow the camera. Their rays are traced in compute shaders against a hierarchy of
 * the loaded world (see RTGIScene::SceneTracker), a fixed number of them a frame, and the screen gathers the
 * probes around each pixel. Reflections take the light of nearby surfaces from the same probes, and that of the sky
 * from a filtered cube map, by how much of it the probes have in sight.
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

	struct Settings
	{
		float ProbeSpacing = 1.0f;  ///< Of the finest cascade, in metres
		float UpdateTime = 1.0f;    ///< Seconds until every probe in view has traced all its rays anew
		float Hysteresis = 0.97f;   ///< Share of its past a probe keeps a frame
		float SkyIntensity = 1.0f;  ///< Times the sky's light in reflections
		bool MultiBounce = true;
		bool AmbientOcclusion = true;  ///< Contact shadows finer than the probes, for every light
		float NormalBias = 0.1f;       ///< Metres
		float ViewBias = 0.3f;         ///< Metres
		float SurfaceDistance = 0.3f;  ///< Metres probes keep from surfaces
		uint DebugView = 0;
		uint DebugCascade = 6;  ///< Cascade whose probes are shown, or all from the cascade count on
		bool LogStatistics = false;
	} settings;

private:
	static constexpr uint kCascades = 6;
	static constexpr int kProbesXY = 16;  // Powers of two: a window is stored in a ring
	static constexpr int kProbesZ = 8;
	static constexpr uint kProbesPerCascade = kProbesXY * kProbesXY * kProbesZ;
	static constexpr uint kProbes = kProbesPerCascade * kCascades;
	static constexpr uint kRaysPerProbe = 256;
	static constexpr uint kFirstRays = 64;           ///< A new probe starts with, all in one frame
	static constexpr uint kSliceRays = 8;            ///< It traces at a time from then on
	static constexpr uint kFirstBudget = 100000;     ///< Rays a frame for new probes
	static constexpr uint kMaxEvents = 2 * kProbes;  ///< A probe reports twice a frame at most
	static constexpr float kLightingRate = 0.5f;     ///< Share of their updates probes take that only light what is on the screen
	static constexpr float kOffscreenRate = 0.25f;   ///< And those that do not even that
	static constexpr uint kSeenFrames = 64;          ///< How long a probe counts as on the screen after it last was
	static constexpr uint kUnknownFrames = 24;       ///< Until the screen has said whether it sees a new one
	static constexpr uint kReadbacks = 4;
	static constexpr uint kCubeMips = 6;
	static constexpr uint kSurroundingsSide = 32;
	static constexpr uint kArrivalBudget = 4;  ///< Times that until a new place is lit

	struct alignas(16) Constants
	{
		float4 cascadeOrigin[kCascades];
		DirectX::XMINT4 cascadeBase[kCascades];
		DirectX::XMINT4 probeCounts;
		uint cascadeCount;
		uint fullCount;
		uint sliceCount;
		uint sliceRays;
		uint sliceStride;
		uint frame;
		uint lightCount;
		uint blocksX;
		DirectX::XMUINT2 dimensions;
		float hysteresis;
		float distanceSharpness;
		float normalBias;
		float viewBias;
		float minFrontfaceDistance;
		float brightnessThreshold;
		float variabilityThreshold;
		float variabilityScale;
		float variabilityRate;
		float skyScale;
		uint multiBounce;
		uint debugView;
		uint debugCascade;
		uint glowRoot;
		uint firstGlow;
		float3 rainSource;
	};
	STATIC_ASSERT_ALIGNAS_16(Constants);

	/** @brief What the game's own shaders need to gather the probes. */
	struct ForwardGrid
	{
		float4 cascadeOrigin[kCascades];
		DirectX::XMINT4 cascadeBase[kCascades];
		DirectX::XMINT4 probeCounts;
		uint cascadeCount;
		float normalBias;
		float viewBias;
		uint ready;
	};

	enum Kernel : uint
	{
		kBake,
		kBakeLandscape,
		kBakeCoverage,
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

	/** @brief What the CPU knows of a probe. */
	struct ProbeState
	{
		uint traces = 0;             ///< Slices traced
		std::uint64_t resetAt = 0;   ///< Schedule frame it last started again
		std::uint64_t seenAt = 0;    ///< Schedule frame it was last on the screen
		std::uint64_t lightsAt = 0;  ///< And last lit what those on the screen see
		float due = 0.0f;            ///< Part of its next slice that has come due
		bool lit = false;            ///< Traced since it was placed
		bool pending = false;        ///< All its rays are due
		bool inactive = false;
	};

	ID3D11ComputeShader* GetShader(Kernel a_kernel);
	void Schedule();
	void Queue(uint a_probe);
	void ReadEvents();
	void ReadUse();
	void MoveCascades();
	void KeepCamera();
	void BindForward();
	void UnbindForward();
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
	float CascadeSpacing(uint a_cascade) const;

	std::array<winrt::com_ptr<ID3D11ComputeShader>, kKernelCount> shaders;
	std::unique_ptr<RTGIScene::SceneTracker> tracker;
	winrt::com_ptr<ID3D11SamplerState> clampSampler, wrapSampler, borderSampler;
	std::unique_ptr<ConstantBuffer> constantBuffer;
	winrt::com_ptr<ID3D11Buffer> worldCamera;  ///< The game's frame constants as the world was lit
	std::unique_ptr<StructuredBuffer> traceListBuffer, resetListBuffer, forwardGrid;
	std::unique_ptr<StructuredBuffer> rays, previousRays, probeUse, probeInfo, probeData, probeVariability, events;
	std::unique_ptr<StructuredBuffer> blockPixels, blockSamples, missedPixels, debugCounts;
	std::unique_ptr<Buffer> missedArguments;
	std::unique_ptr<Texture2D> irradianceAtlas, irradianceSum, broadAtlas, broadSum, distanceAtlas, distanceSum, radianceAtlas, radianceSum, radianceWeights, irradianceTexture;
	std::unique_ptr<Texture2D> skyTexture, filteredSky, surroundingsTexture;
	std::unique_ptr<Texture2D> packedDepth, rawOcclusionTexture, occlusionTexture;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 8> packedDepthMips;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kCubeMips> filteredSkyMips;
	winrt::com_ptr<ID3D11ShaderResourceView> occluderTable;
	std::array<winrt::com_ptr<ID3D11Buffer>, kReadbacks> eventReadbacks, useReadbacks, countReadbacks;
	std::array<std::uint64_t, kReadbacks> eventFrames{};

	std::vector<ProbeState> probes;
	std::vector<uint> pending;
	std::vector<TraceEntry> traceList;
	std::vector<uint> resetList;
	std::array<DirectX::XMINT3, kCascades> cascadeBase{};
	std::array<double, kCascades> cascadeMovedAt{};
	float3 cascadeCenter{};
	bool forwardReady = false;  ///< Whether the probes have light for the shaders of what is drawn
	bool cascadesPlaced = false;
	bool sceneSettled = false;
	bool arriving = true;
	bool skyHidden = false;
	bool firstLight = true;  ///< Some probe of a new place has yet to be traced: the game's ambient light stays
	uint unlitCount = kProbes;
	std::atomic_bool resetRequested = false;
	std::atomic_bool restartProbes = false;
	uint logFrame = 0;
	float spacingInUse = 0.0f;
	uint fullCount = 0, sliceCount = 0;
	float frameTime = 1.0f / 60.0f;  ///< In seconds, smoothed
	double slicesTraced = 0.0;       ///< By each probe since the start
	uint eventCount = 0;
	uint seenCount = 0;
	uint litCount = 0;  ///< Not seen, but lighting what is
	uint inactiveCount = 0;
	std::uint64_t scheduleFrame = 0;
	std::array<uint, 4> matchCounts{};
};
