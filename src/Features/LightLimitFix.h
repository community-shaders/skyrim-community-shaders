#pragma once

#include "Buffer.h"
#include "OverlayFeature.h"
#include "Snapshot/Ticks.h"
#include "Utils/Setting.h"

#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

struct LightLimitFixLights;
namespace Snapshot
{
	struct FrameSnapshot;
}

struct LightLimitFix : OverlayFeature
{
	static constexpr uint MAX_LIGHTS = 1024;
	// ClusterCullingCS stages every light in one thread group (16 x 16 x 4) of shared memory.
	static_assert(MAX_LIGHTS <= 16 * 16 * 4);

	struct ParticleLightConfig
	{
		bool cull = false;
	};

	struct ParticleLightConfigStore
	{
		ankerl::unordered_dense::map<std::string, ParticleLightConfig> configs;

		void Load();
		/** @brief The config named as a_texturePath's file without its extension, or null. Any thread: Load runs once, at start-up. */
		const ParticleLightConfig* Find(std::string_view a_texturePath) const;
	};

	struct ResolvedParticleLight
	{
		RE::NiPoint3 position;
		RE::NiColorA color;
		float radius;
	};

	struct VertexColorCacheEntry
	{
		bool valid = false;
		bool colorManagementEnabled = false;
		bool acescgEnabled = false;
		ParticleLightConfig config{};
		RE::NiColorA baseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
	};

	ParticleLightConfigStore particleLightConfigs;
	/** @brief The particle light config of a source texture, or null. Any thread. */
	const ParticleLightConfig* FindParticleLightConfig(const char* a_texturePath) const { return a_texturePath ? particleLightConfigs.Find(a_texturePath) : nullptr; }

	eastl::hash_map<RE::BSGeometry*, VertexColorCacheEntry> vertexColorCache;
	eastl::vector<ResolvedParticleLight> queuedParticleLights;
	eastl::vector<ResolvedParticleLight> currentParticleLights;
	std::shared_mutex particleLightsMutex;

	/** @brief Inspect particle lights before their geometry draws. */
	bool WantsRenderPassSkipHook() const override { return true; }
	/** @brief Queue particle lights and skip only their culled source passes. */
	bool ShouldSkipRenderPass(const RE::BSRenderPass* a_pass) override;

public:
	LightLimitFix();

	virtual inline std::string GetName() override { return "Light Limit Fix"; }
	virtual std::string GetDisplayName() override { return T("feature.light_limit_fix.name", "Light Limit Fix"); }
	virtual inline std::string GetShortName() override { return "LightLimitFix"; }
	virtual inline std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.light_limit_fix.description", "Light Limit Fix removes the vanilla game's 4-light limit, allowing unlimited dynamic lights in scenes.\nThis dramatically improves lighting quality and enables more realistic illumination scenarios."),
			{ T("feature.light_limit_fix.key_feature_1", "Removes 4-light limit"),
				T("feature.light_limit_fix.key_feature_2", "Unlimited dynamic lights"),
				T("feature.light_limit_fix.key_feature_3", "Improved lighting quality"),
				T("feature.light_limit_fix.key_feature_4", "Enhanced visual realism") } };
	};

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	/** @brief Flags describing light properties for clustered rendering. */
	enum class LightFlags : std::uint32_t
	{
		PortalStrict = (1 << 0),
		Shadow = (1 << 1), /**< Has an engine shadow mask channel (shadowMaskIndex). */
		Simple = (1 << 2),
		ShadowCaster = (1 << 3),   /**< Is a BSShadowLight, whether or not it has shadow data this frame. */
		LocalShadow = (1 << 4),    /**< Has a cached local shadow slice (localShadowIndex). */
		Lightning = (1 << 5),      /**< Current-frame source; excluded from fog's light history. */
		NoWater = (1 << 6),        /**< BSLight::affectWater is off, so water skips it. */
		PlayerAttached = (1 << 7), /**< Under the player's 3D (a held torch); excluded from local contact shadows. */

		Initialised = (1 << 8),
		Disabled = (1 << 9),
		InverseSquare = (1 << 10),
		Linear = (1 << 11),
	};

	struct PositionOpt
	{
		float3 data;
		uint pad0;
	};

	struct alignas(16) LightData
	{
		float3 color;
		float fade = 1.0f;
		float radius;
		float invRadius;
		float fadeZone;
		float sizeBias;
		PositionOpt positionWS;
		uint128_t roomFlags = uint32_t(0);
		stl::enumeration<LightFlags> lightFlags;
		uint32_t shadowMaskIndex = 0;
		uint32_t localShadowIndex = 0;
		uint pad1;
	};
	STATIC_ASSERT_ALIGNAS_16(LightData);

	/** @brief A light's values from the simulation publication's scene record (free), for ProcessLight. */
	struct PublishedLightValues
	{
		RE::NiColor diffuse;
		float radius;
		float fade;
	};

	/** @brief A captured position without a presentation clock. */
	static constexpr std::uint8_t kNoClock = 0xFF;

	/**
	* @brief A scene light as UpdateLights takes it of the engine: ProcessLight's values, the NiLight's position and radius, the BSLight's
	* fade, flags and rooms, and a shadow light's mask channel. Native's game half takes the list (CaptureLights) after the queued lights
	* and the shadow casters; the render half reads only it. Lights and rooms are keys, never read through on the render side.
	*/
	struct CapturedLight
	{
		// LightData first and the rest in 64 bytes: no padding for its alignment (C4324).
		LightData data{};
		RE::BSLight* light = nullptr;
		RE::NiPoint3 position{};
		float lodDimmer = 0.0f;
		float lightRadius = 0.0f;  // NiLight radius.x
		uint32_t maskIndex = 0;    // GetShadowMaskIndex
		bool global = false;       // IsGlobalLight: no rooms
		bool shadowLight = false;
		bool frustum = false;
		bool shadowMapRendered = false;  // IsShadowMapRendered
		bool lodFade = false;            // BSLight::lodFade: the light dims with its distance from the eye
		bool affectWater = true;         // BSLight::affectWater: off, water skips the light
		bool playerAttached = false;     // under the player's 3D: a held torch
		// The capture's presentation clock for the position (Simulation::Publication::Clock): Lane for a scene record of the lane's step,
		// Main for a light read live on the main pass. kNoClock outside the capture.
		std::uint8_t clock = kNoClock;
		std::uint8_t probe = 0;  // with the stall probe: 1 the player carries it, 2 the watched NPC does
		std::vector<RE::NiNode*> rooms;  // the rooms and portal nodes the light reaches
		// The sphere of the object the light belongs to (ScreenSpaceShadows::FindLightFixture), from the light's position; radius 0 for none.
		RE::NiPoint3 fixtureOffset{};
		float fixtureRadius = 0.0f;
	};

	/** @brief An actor the local shadow cache's caster tracking weighs lights by: the player or a high process actor with 3D. */
	struct CapturedActor
	{
		RE::NiPoint3 position{};
		RE::FormID formID = 0;
		bool dead = false;
		bool player = false;  // on the main clock; every other actor is on the lane's
	};

	/** @brief An active shadow light as the caster tracking reads it: its NiLight's placement, radius and hidden bit. Keys only. */
	struct CapturedShadowLight
	{
		RE::NiMatrix3 rotation{};
		RE::NiPoint3 position{};
		float radius = 0.0f;
		RE::BSShadowLight* light = nullptr;
		RE::NiLight* niLight = nullptr;
		bool hidden = false;
		bool pinned = false;  // a flickering light: position is the rest position its shadow renders from
	};

	/**
	* @brief Game side, native: the scene's lights for this update's render half (the driver's Prepared), with a_snapshot's sample
	* times for the presentation blend.
	*/
	std::shared_ptr<const LightLimitFixLights> CaptureLights(const Snapshot::FrameSnapshot& a_snapshot);

	static constexpr uint32_t SHADOW_MASK_CHANNEL_COUNT = 4;
	static constexpr uint32_t NO_SHADOW_MASK_INDEX = 255;
	static constexpr uint32_t ENGINE_SHADOW_MAP_SLICES = 8;
	static constexpr uint32_t MIN_LOCAL_SHADOW_SLOTS = 4;
	static constexpr uint32_t MAX_LOCAL_SHADOW_SLOTS = 64;
	/** @brief Frames to wait before retrying a cache allocation that failed. */
	static constexpr uint32_t LOCAL_SHADOW_ALLOC_RETRY_FRAMES = 600;
	static constexpr uint32_t LOCAL_SHADOW_SWEEP_INTERVAL = 30;
	static constexpr uint32_t LOCAL_SHADOW_EVICT_AGE = 120;
	static constexpr uint32_t LOCAL_SHADOW_REJECT_MAX_FRAMES = 120;
	static constexpr uint32_t LOCAL_SHADOW_CAMERA_HOLD_FRAMES = 60;
	/** @brief Frames a caster stays on screen after its light sphere leaves the view frustum. */
	static constexpr uint32_t LOCAL_SHADOW_SCREEN_HOLD_FRAMES = 30;
	static constexpr float LOCAL_SHADOW_FADE_IN_FRAMES = 10.0f;
	static constexpr uint32_t LOCAL_SHADOW_STATIC_STARVE_FRAMES = 60;
	/** @brief Frames an on-screen light may go without a cached map, while the cache could take it, before the log warns. */
	static constexpr uint32_t LOCAL_SHADOW_STARVED_FRAMES = 300;
	static constexpr float LOCAL_SHADOW_AGE_URGENCY = 64.0f;
	static constexpr float LOCAL_SHADOW_ACTOR_SCORE = 1000.0f;
	static constexpr uint32_t LOCAL_SHADOW_TYPE_SPOT = 0;
	static constexpr uint32_t LOCAL_SHADOW_TYPE_HEMISPHERE = 1;
	static constexpr uint32_t LOCAL_SHADOW_TYPE_OMNI = 2;
	static constexpr float LOCAL_SHADOW_ACTOR_EXTENT = 96.0f;
	static constexpr float LOCAL_SHADOW_ANIMATION_SPEED = 90.0f;
	static constexpr float LOCAL_SHADOW_MAX_SLACK = 24.0f;
	static constexpr float LOCAL_SHADOW_DEFAULT_POISSON_RADIUS = 4.0f;
	static constexpr float LOCAL_SHADOW_TELEPORT_DISTANCE = 128.0f;
	static constexpr float LOCAL_SHADOW_TELEPORT_RADIUS_FRACTION = 0.25f;
	static constexpr std::array<uint32_t, 3> LOCAL_SHADOW_RESOLUTION_OPTIONS = { 512, 1024, 2048 };
	static constexpr std::array<uint32_t, 3> LOCAL_SHADOW_SAMPLE_OPTIONS = { 1, 4, 8 };
	static constexpr uint32_t LOCAL_SHADOW_MIN_RESOLUTION = 128;
	static constexpr float LOCAL_SHADOW_FILTER_SCALE_MIN = 0.25f;
	static constexpr float LOCAL_SHADOW_FILTER_SCALE_MAX = 2.0f;
	static constexpr float LOCAL_SHADOW_MAX_POISSON_RADIUS = 16.0f;
	/** @brief Base depth bias per engine texel, scaled by the light's shadowBiasScale to match the engine's own bias. */
	static constexpr float LOCAL_SHADOW_DEPTH_BIAS = 0.00025f;
	static constexpr float LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF = 2.0f;
	/** @brief Score tiers: never-rendered casters outrank moved casters, which outrank actor-lit and static casters. */
	static constexpr float LOCAL_SHADOW_NEWCOMER_SCORE = 1000000.0f;
	static constexpr float LOCAL_SHADOW_MOVED_SCORE = 100000.0f;
	static constexpr float LOCAL_SHADOW_MOVE_THRESHOLD = 12.0f;
	static constexpr float LOCAL_SHADOW_MOVE_RADIUS_FRACTION = 0.02f;
	static constexpr float LOCAL_SHADOW_FLICKER_REACH = 1.5f;
	static constexpr float LOCAL_SHADOW_STATIC_IMPORTANCE_BASE = 0.25f;
	static constexpr float LOCAL_SHADOW_ACTOR_MAX_SPEED = 64.0f;
	static constexpr float LOCAL_SHADOW_ACTOR_REST_SPEED = 0.5f;
	static constexpr float LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE = 512.0f;
	static constexpr float LOCAL_SHADOW_ACTOR_EDGE_WEIGHT = 0.25f;
	static constexpr float LOCAL_SHADOW_ACTOR_STALENESS_WEIGHT = 0.15f;
	static constexpr float LOCAL_SHADOW_ACTOR_STICKY_BONUS = 0.5f;
	static constexpr float LOCAL_SHADOW_INTERVAL_EMA_WEIGHT = 0.3f;
	static constexpr float LOCAL_SHADOW_INTERVAL_EMA_MAX = 60.0f;
	static constexpr uint32_t LOCAL_SHADOW_REJECT_BASE_FRAMES = 15;
	static constexpr uint32_t LOCAL_SHADOW_REJECT_MAX_STREAK = 4;
	static constexpr float LOCAL_SHADOW_MAX_FRAME_TIME = 0.1f;
	static constexpr uint32_t LOCAL_SHADOW_LOG_INTERVAL_FRAMES = 600;
	/** @brief Must match numthreads in LocalShadowCopyCS.hlsl. */
	static constexpr uint32_t LOCAL_SHADOW_COPY_GROUP_SIZE = 8;

	struct alignas(16) LocalShadowData
	{
		float4x4 ShadowProj;
		float4 Params;
		float4 Params2;
		float4 Origin;
	};
	STATIC_ASSERT_ALIGNAS_16(LocalShadowData);

	struct alignas(16) LocalShadowCopyCB
	{
		uint SourceSlice;
		uint TargetSlice;
		uint Scale;
		uint TargetSize;
	};
	STATIC_ASSERT_ALIGNAS_16(LocalShadowCopyCB);

	/** @brief One engine shadow map slice the frame copies into a cache slot. */
	struct LocalShadowCopy
	{
		uint32_t sourceSlice;
		uint32_t targetSlot;
	};

	/** @brief Per-light bookkeeping for the local shadow cache and the caster rotation. */
	struct LocalShadowCaster
	{
		RE::BSShadowLight* light = nullptr;
		RE::NiLight* niLight = nullptr;
		int32_t slice = -1;
		uint32_t lastSeenFrame = 0;
		uint32_t lastEvaluatedFrame = 0;
		uint32_t lastEligibleFrame = 0;
		uint32_t lastRenderedFrame = 0;
		uint32_t lastOnScreenFrame = 0;
		/** @brief First render into the current slice, which starts the light's fade-in. */
		uint32_t shadowReadyFrame = 0;
		/** @brief Frame the engine rendered this caster but no cache slice was available, which is not an engine rejection. */
		uint32_t slotDeniedFrame = 0;
		uint32_t rejectUntilFrame = 0;
		uint32_t rejectStreak = 0;
		/** @brief Frame Drawcall Limit Fix's game half refused the light (its own tests or no room shared with the camera). */
		uint32_t refusedFrame = 0;
		/** @brief First frame of the light's current run on screen without a cached map, 0 outside one. */
		uint32_t starvedSince = 0;
		bool starvedLogged = false;
		RE::NiPoint3 position{};
		RE::NiPoint3 renderedPosition{};
		RE::NiMatrix3 rotation{};
		RE::NiMatrix3 renderedRotation{};
		float radius = 0.0f;
		float importance = 0.0f;
		float score = -1.0f;
		float actorImportance = 0.0f;
		float actorSpeed = 0.0f;
		float intervalEma = 1.0f;
		bool pinned = false;  // a flickering light: position is the rest position it jitters around, which the shadow renders from
		bool hidden = false;
		bool dynamic = false;
		float4x4 shadowProj{};
		float4 shadowParams{};
		float4 shadowParams2{};
	};

	void AddParticleLightsToBuffer(eastl::vector<LightData>& a_lightsData);
	/** @brief Where CS draws the frame: the lights of the sprites Drawcall Limit Fix draws or hides, placed for the drawn camera. */
	void AddSpriteLightsToBuffer(eastl::vector<LightData>& a_lightsData);
	void AddParticleLight(const ResolvedParticleLight& a_light, eastl::vector<LightData>& a_lightsData);

	struct ClusterAABB
	{
		float4 minPoint;
		float4 maxPoint;
	};

	struct alignas(16) LightGrid
	{
		uint offset;
		uint lightCount;
		uint pad0[2];
	};
	STATIC_ASSERT_ALIGNAS_16(LightGrid);

	struct alignas(16) LightBuildingCB
	{
		float LightsNear;
		float LightsFar;
		uint pad0[2];
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(LightBuildingCB);

	struct alignas(16) LightCullingCB
	{
		uint LightCount;
		uint pad[3];
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(LightCullingCB);

	struct alignas(16) PerFrame
	{
		uint EnableLightsVisualisation;
		uint LightsVisualisationMode;
		float pad0[2];
		uint ClusterSize[4];
		uint EnableLocalShadows;
		uint LocalShadowSamples;
		float LocalShadowFilterRadius;
		float LocalShadowTexelSize;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	/** @brief Populates and returns the per-frame constant buffer data for light visualization settings. */
	PerFrame GetCommonBufferData();

	struct alignas(16) StrictLightDataCB
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;
		LightData StrictLights[15];
	};
	STATIC_ASSERT_ALIGNAS_16(StrictLightDataCB);

	StrictLightDataCB strictLightDataTemp;

	ConstantBuffer* strictLightDataCB = nullptr;

	bool lightsVisualisationDefine = false;  ///< Whether LLFDEBUG is in the compile defines.

	ID3D11ComputeShader* clusterBuildingCS = nullptr;
	ID3D11ComputeShader* clusterCullingCS = nullptr;

	ConstantBuffer* lightBuildingCB = nullptr;
	ConstantBuffer* lightCullingCB = nullptr;

	eastl::unique_ptr<Buffer> lights = nullptr;
	eastl::unique_ptr<Buffer> clusters = nullptr;
	eastl::unique_ptr<Buffer> lightIndexCounter = nullptr;
	eastl::unique_ptr<Buffer> lightIndexList = nullptr;
	eastl::unique_ptr<Buffer> lightGrid = nullptr;
	// The cluster count the D3D11 culling set is made for (SetupResources).
	uint legacyClusterCount = 0;

	/** @brief Creates the D3D11 culling shaders and buffers on first use: the fallback when the render graph does not cull. */
	void EnsureLegacyCulling();

	std::uint32_t lightCount = 0;
	/** @brief Scene lights at the start of the lights buffer, in its order. The entries after them have no NiLight. Valid within the frame; empty when CS draws it. */
	std::vector<RE::NiLight*> sceneLights;
	/** @brief Per light of the lights buffer when CS draws the frame: the camera-relative sphere of the object it belongs to, w 0 for none. The entries after the scene lights have none. Render thread. */
	std::vector<float4> lightFixtures;
	std::uint32_t particleLightCount = 0;
	float lightsNear = 1;
	float lightsFar = 16384;

	RE::NiPoint3 eyePositionCached{};
	bool wasEmpty = false;
	bool wasWorld = false;
	bool wasFirstPerson = false;
	RE::NiPoint3 previousWorldEyePosition{};
	int previousRoomIndex = -1;
	uint previousShadowBitMask = 0;

	Util::FrameChecker frameChecker;

	/** @brief Creates GPU buffers, compute shaders, and constant buffers for clustered lighting. */
	virtual void SetupResources() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief End of frame: makes the LLFDEBUG define follow the lights visualisation setting. */
	virtual void Reset() override;

	/** @brief Draws the ImGui settings UI for light limit fix configuration and debug visualization. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	/** @brief Draws the debug overlay warning when light visualization is enabled. */
	virtual void DrawOverlay() override;
	/** @brief Returns whether the debug overlay should be displayed. */
	virtual bool IsOverlayVisible() const override { return settings.EnableLightsVisualisation; }

	/** @brief Installs shader setup geometry hooks and the inverse-square light creation and luminance hooks. */
	virtual void PostPostLoad() override;
	/** @brief Unlocks the vanilla magic light limit on data load. */
	virtual void DataLoaded() override;
	/** @brief Recompiles the cluster building and culling compute shaders. */
	virtual void ClearShaderCache() override;

	/**
	 * @brief Calculates the distance from the camera to a light for culling purposes.
	 * @param a_lightPosition World-space position of the light.
	 * @param a_radius The light's effective radius.
	 * @return The effective distance for sorting/culling.
	 */
	float CalculateLightDistance(float3 a_lightPosition, float a_radius);
	/**
	 * @brief Sets the world-space position of a light relative to the cached eye position.
	 * @param a_light The light data struct to update.
	 * @param a_initialPosition The light's world-space position.
	 * @param a_cached Whether to use the cached eye position or recompute it.
	 */
	void SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition, bool a_cached = true);
	/** @brief Gathers all active scene lights and uploads them to the GPU light buffer. */
	void UpdateLights();
	/** @brief The active lights of a_node as CapturedLights, read now (the capture, or a frame the engine draws). */
	/** @brief The shadow scene node's lights. a_capture: the native game half's capture, which takes the lights that the simulation's step writes from the scene family. */
	void ReadLights(RE::ShadowSceneNode* a_node, std::vector<CapturedLight>& a_out, bool a_capture = false);

	/** @brief The object a captured light belongs to, kept between captures. Game thread. */
	struct CapturedFixture
	{
		RE::ObjectRefHandle ref;
		std::uint32_t searched = 0;  // the attach generation of the last search
		std::uint64_t seen = 0;      // the capture that last had the light
	};
	std::unordered_map<const RE::NiLight*, CapturedFixture> capturedFixtures;
	std::uint64_t fixtureCapture = 0;
	std::size_t fixtureCursor = 0;
	/**
	 * @brief Fills the lights' fixture spheres for the local contact shadows, in the capture. A new light searches
	 * its cell at once. One without a fixture searches again only after a reference's 3D was attached, a few of them per capture.
	 */
	void CaptureFixtures(std::vector<CapturedLight>& a_lights);
	/** @brief At Drawcall Limit Fix's install. Follows the attached references CaptureFixtures searches again for. */
	static void FollowAttachedFixtures();
	/** @brief The caster tracking's inputs, read now (the capture, or a frame the engine draws): the actors and a_node's active shadow lights. */
	static void ReadCasterInputs(RE::ShadowSceneNode* a_node, std::vector<CapturedActor>& a_actors, std::vector<CapturedShadowLight>& a_lights);
	/** @brief Rebuilds the light cluster structure and performs GPU light culling. */
	void UpdateStructure();
	/** @brief Runs the light update and binds clustered light SRVs for the frame. */
	virtual void Prepass() override;
	/** @brief Copies the shadow maps the engine just rendered into the local shadow cache. */
	virtual void EarlyPrepass() override;

	eastl::vector<LocalShadowCaster> localShadowCasters;
	ankerl::unordered_dense::map<RE::BSShadowLight*, uint32_t> localShadowCasterLookup;
	eastl::vector<RE::BSShadowLight*> localShadowAllowed;
	eastl::vector<RE::BSShadowLight*> localShadowSliceOwner;
	/** @brief An actor in the newest snapshot, and how far it moved to it. */
	struct LocalShadowActorStep
	{
		RE::NiPoint3 position;
		float speed = 0.0f;
	};
	struct LocalShadowActor
	{
		RE::NiPoint3 position;
		float speed = 0.0f;
	};

	eastl::vector<LocalShadowActor> localShadowActors;
	ankerl::unordered_dense::map<RE::FormID, LocalShadowActorStep> localShadowActorHistory;
	ankerl::unordered_dense::map<RE::FormID, LocalShadowActorStep> localShadowActorHistoryNext;
	Snapshot::UpdateTick localShadowActorTick;  // the snapshot the actors' history last stepped for
	float localShadowStepSeconds = 0.0f;        // the game seconds of that step, kept while the snapshot repeats
	bool localShadowSelecting = false;
	bool localShadowHooksInstalled = false;
	/**
	 * @brief The cache follows Drawcall Limit Fix's shadow views (LocalShadowsFollowDCLF at startup). The caster rotation then
	 * orders DCLF's selection (PickDCLFLocalShadowLights, LocalShadowRotation) instead of the engine's UpdateCamera filter.
	 */
	bool localShadowFollowsDCLF = false;
	/** @brief A local light's first view that Drawcall Limit Fix drew this frame, with the depth target and slice it drew into. */
	struct LocalShadowDrawnView
	{
		RE::BSShadowLight* light = nullptr;
		uint32_t target = 0;
		uint32_t slice = 0;
	};
	/** @brief This frame's, taken at EarlyPrepass while the cache follows Drawcall Limit Fix. */
	eastl::vector<LocalShadowDrawnView> localShadowDrawnViews;
	/** @brief The render pick started this frame's tracking, so EarlyPrepass does not track again. */
	bool localShadowTrackedForPick = false;
	mutable std::mutex localShadowRotationLock;
	std::shared_ptr<const std::vector<const RE::BSShadowLight*>> localShadowRotation;
	bool localShadowPinInstalled = false;  ///< The EnableLight call hook is in place, so flickering casters are pinned for both EnableLight and UpdateCamera.
	/**
	* @brief True inside the engine's first-person pass, which rebases posAdjust, so shaders take the world eye from WorldEyePosition.
	* Never set in native, whose first-person view draws with the eye its rows are relative to.
	*/
	bool localShadowFirstPersonPass = false;
	uint32_t localShadowFrame = 0;
	uint32_t localShadowEngineBudget = SHADOW_MASK_CHANNEL_COUNT - 1;
	RE::NiPoint3 localShadowCameraPosition{};

	eastl::unique_ptr<Texture2D> localShadowCache = nullptr;
	eastl::unique_ptr<Buffer> localShadowBuffer = nullptr;
	ConstantBuffer* localShadowCopyCB = nullptr;
	ID3D11ComputeShader* localShadowCopyCS = nullptr;
	bool localShadowCopyCSCompiled = false;
	uint32_t localShadowCacheSlots = 0;
	uint32_t localShadowRequestedSlots = 0;
	uint32_t localShadowCacheResolution = 0;
	uint32_t localShadowEngineResolution = 0;
	DXGI_FORMAT localShadowCacheFormat = DXGI_FORMAT_UNKNOWN;
	uint32_t localShadowEngineMipLevels = 1;
	uint32_t localShadowEngineSlices = 0;
	bool localShadowDirectCopy = false;
	// The cache lives on the render graph (ORGLocalShadows) rather than in localShadowCache/localShadowBuffer, for the session.
	// Its shape then follows the adopted frame revision (FollowLocalShadowGraph).
	bool localShadowOnGraph = false;
	// The frame's description, the same for both paths: the slices to copy and every slot's data.
	eastl::vector<LocalShadowCopy> localShadowFrameCopies;
	eastl::vector<LocalShadowData> localShadowFrameData;
	uint32_t localShadowAllocFailedFrame = 0;
	RE::Setting* poissonRadiusScaleSetting = nullptr;
	bool poissonRadiusScaleLookedUp = false;

	uint32_t localShadowStatTracked = 0;
	uint32_t localShadowStatCached = 0;
	uint32_t localShadowStatRendered = 0;

	/** @brief True when local shadows are enabled and their hooks were installed at startup. */
	bool IsLocalShadowsEnabled() const { return settings.EnableLocalShadows && localShadowHooksInstalled; }
	/**
	 * @brief Whether Drawcall Limit Fix draws the shadow maps (graph mode), for its own port of the engine's light selection. The cache then
	 * follows the local lights' views DCLF's shadow epoch draws, and the caster rotation orders DCLF's selection instead of going
	 * through the engine's UpdateCamera (FilterLocalShadowCaster), which DCLF's selection does not call. Decided once, at PostPostLoad.
	 */
	static bool LocalShadowsFollowDCLF();
	/**
	 * @brief This frame's lights (t35): the render graph's buffer when it culled the clusters, else the D3D11 fallback's.
	 * Valid for consumers that run after Prepass.
	 */
	ID3D11ShaderResourceView* GetLightsSRV() const;
	/**
	 * @brief This frame's light index list: the render graph's when it culled the clusters, else the D3D11 fallback's.
	 * Valid for consumers that run after Prepass.
	 */
	ID3D11ShaderResourceView* GetLightIndexListSRV() const;
	/** @brief This frame's light grid, from the same source as GetLightIndexListSRV. */
	ID3D11ShaderResourceView* GetLightGridSRV() const;
	/**
	 * @brief True when the frame has a cache: on the render graph, the adopted revision's (its slots), else the D3D11 texture
	 * while local shadows are enabled.
	 */
	bool IsLocalShadowCacheActive() const { return localShadowOnGraph ? localShadowHooksInstalled && localShadowCacheSlots != 0 : IsLocalShadowsEnabled() && localShadowCache; }
	/** @brief The cache's slots for the slots setting, clamped to MIN_LOCAL_SHADOW_SLOTS and MAX_LOCAL_SHADOW_SLOTS. */
	static uint32_t LocalShadowSlotsFor(uint32_t a_setting);
	/**
	 * @brief The cache's resolution for the resolution setting (0 matches the engine) and the engine's shadow map resolution.
	 * The engine's resolution over it is a power of two, since LocalShadowCopyCS tree-reduces.
	 */
	static uint32_t LocalShadowResolutionFor(uint32_t a_setting, uint32_t a_engineResolution);
	/** @brief The cache's slot data (t102): the render graph's export or the D3D11 buffer; null without a cache. */
	ID3D11ShaderResourceView* GetLocalShadowDataSRV() const;
	/** @brief The cache's shadow maps (t103), from the same source as GetLocalShadowDataSRV. */
	ID3D11ShaderResourceView* GetLocalShadowCacheSRV() const;
	/** @brief Draws the experimental local shadow settings. */
	void DrawLocalShadowSettings();
	void DrawLightAttachSettings();
	/** @brief Compiles LocalShadowCopyCS and its constant buffer on first use; false when compilation failed. */
	bool EnsureLocalShadowCopyShader();
	/** @brief True when the engine found the caster in range within the camera hold window. */
	static bool IsLocalShadowCasterInView(const LocalShadowCaster& a_caster, uint32_t a_frame);
	/** @brief True when the caster's light sphere touched the view frustum within the screen hold window. */
	static bool IsLocalShadowCasterOnScreen(const LocalShadowCaster& a_caster, uint32_t a_frame) { return a_frame - a_caster.lastOnScreenFrame <= LOCAL_SHADOW_SCREEN_HOLD_FRAMES; }
	/** @brief Video memory of one cache slice; the cache format is always R16_UNORM or R32_FLOAT. */
	static uint64_t GetLocalShadowSlotBytes(uint32_t a_resolution, DXGI_FORMAT a_format) { return static_cast<uint64_t>(a_resolution) * a_resolution * (a_format == DXGI_FORMAT_R16_UNORM ? 2 : 4); }
	/** @brief Ramps from near 0 to 1 over LOCAL_SHADOW_FADE_IN_FRAMES after the caster's slot was first filled. */
	static float GetLocalShadowFadeIn(const LocalShadowCaster& a_caster, uint32_t a_frame) { return std::min(static_cast<float>(a_frame - a_caster.shadowReadyFrame + 1) / LOCAL_SHADOW_FADE_IN_FRAMES, 1.0f); }

	/**
	 * @brief Picks which shadow casters the engine may render this frame so the cache covers every caster over time.
	 * Runs before the engine selects its point/spot shadow-casting lights.
	 */
	void ScheduleLocalShadowCasters();
	/** @brief What ScoreLocalShadowCasters found beside the scores. */
	struct LocalShadowScores
	{
		bool needsSweep = false;     // a caster the engine has not evaluated for LOCAL_SHADOW_SWEEP_INTERVAL frames
		bool admissionOpen = false;  // the cache has a slice a newcomer may take
	};
	/**
	 * @brief The rotation's scores: every tracked caster's score for this frame, and in a_order, unsorted, the casters that may
	 * draw (newcomers past the slices they may reclaim left out). The one scheduler of the D3D11 engine's selection and of
	 * Drawcall Limit Fix's.
	 */
	LocalShadowScores ScoreLocalShadowCasters(eastl::vector<uint32_t>& a_order);
	/**
	 * @brief Orders the best a_capacity casters of a_order first, by score, with a static caster starved of renders swapped in
	 * when only actor-lit ones would draw. Returns how many lead a_order.
	 */
	size_t PickLocalShadowCasters(eastl::vector<uint32_t>& a_order, size_t a_capacity);
	/** @brief Warns once per light that stays on screen for LOCAL_SHADOW_STARVED_FRAMES with no cached map while a_admissionOpen. */
	void NoteStarvedLocalShadowCasters(bool a_admissionOpen);
	/**
	 * @brief Render thread, Drawcall Limit Fix's render pick, while the cache follows it: starts the cache's frame, then scores
	 * the casters and gives in a_out the lights to draw, best first, at most a_room of a_candidates (the game half's candidates
	 * the drawn camera sees), after a_required (the focus host, which always draws). a_refused: the lights the game half
	 * refused. False when the cache does not follow Drawcall Limit
	 * Fix or has no slots: the pick keeps the engine's order.
	 */
	bool PickDCLFLocalShadowLights(std::span<const RE::BSShadowLight* const> a_candidates, std::span<const RE::BSShadowLight* const> a_required,
		std::span<const RE::BSShadowLight* const> a_refused, uint32_t a_room, std::vector<const RE::BSShadowLight*>& a_out);
	/** @brief Render thread, after the frame's copies: publishes the rotation's order for Drawcall Limit Fix's game half, or none without a cache. */
	void PublishLocalShadowRotation();
	/**
	 * @brief Any thread: the shadow lights in the rotation's last published order, best first, or null while the cache does not
	 * follow Drawcall Limit Fix. Lights are keys only.
	 */
	std::shared_ptr<const std::vector<const RE::BSShadowLight*>> LocalShadowRotation() const;
	/**
	 * @brief Starts the cache's frame: follows the graph's adopted cache, then tracks the scene's shadow lights, their actors and
	 * their place on screen, and drops lights that left. False when there is no cache this frame.
	 */
	bool TrackLocalShadowCasters();
	/**
	 * @brief EarlyPrepass, while the cache follows Drawcall Limit Fix: takes the local lights' views DCLF drew this frame, which
	 * count as in range. Starts the cache's frame when the render pick did not (PickDCLFLocalShadowLights); a light on screen then
	 * counts as in range too, in place of the engine's UpdateCamera result.
	 */
	void FollowDCLFShadowViews();
	/** @brief Point/spot shadow maps the engine can render this frame: every mask channel, minus one when the sun takes a shadow map. */
	static uint32_t GetEngineLocalShadowBudget();
	/**
	 * @brief Records the engine's own range test for a caster and hides casters not scheduled this frame.
	 * @param a_light The shadow light being evaluated by the engine.
	 * @param a_result The engine's UpdateCamera result.
	 * @return The result the engine should see.
	 */
	bool FilterLocalShadowCaster(RE::BSShadowLight* a_light, const RE::NiCamera* a_camera, bool a_result);
	/** @brief Moves a flickering caster's light to its rest position for UpdateCamera and EnableLight; returns the light to restore from a_saved, or nullptr. */
	RE::NiLight* PinLocalShadowOrigin(RE::BSShadowLight* a_light, RE::NiPoint3& a_saved);
	/** @brief Movement amplitude of a light whose LIGH flickers or pulses, 0 otherwise. Slow flicker never moves the light, and the sign of the LIGH value is ignored. */
	static float GetFlickerAmplitude(RE::NiLight* a_niLight);
	/** @brief The parent node a flickering light jitters around, which its shadow renders from. False, with a_position kept, for any other light. */
	static bool GetShadowRestPosition(RE::NiLight& a_niLight, RE::NiPoint3& a_position);
	/** @brief Copies this frame's engine shadow map slices into the cache and uploads the projection data. */
	void CopyLocalShadowMaps();
	/** @brief The D3D11 path of the frame's description: copies the slices into the D3D11 cache and uploads the slot data. */
	void CommitLocalShadowFrameD3D11(ID3D11Texture2D* a_engineShadowMaps, ID3D11ShaderResourceView* a_engineShadowMapsSRV);

	/** @brief Binds the local shadow cache and projection buffer for pixel shaders. */
	void BindLocalShadowResources();
	/** @brief D3D11 only: creates or recreates the cache texture and projection buffer to match the settings and the engine shadow map. */
	void EnsureLocalShadowResources(ID3D11Texture2D* a_engineShadowMaps);
	/**
	 * @brief Render graph only: takes the adopted revision's cache shape. A new shape holds none of the old slices, so every slice
	 * assignment is forgotten. Nothing is made or released here.
	 */
	void FollowLocalShadowGraph();
	/** @brief Releases the cache resources and forgets every slice assignment. */
	void ReleaseLocalShadowResources();
	/** @brief Finds a free cache slice or reclaims the least recently rendered reclaimable one; an actor-lit caster may take the least important static caster's slice. */
	int32_t AcquireLocalShadowSlice(RE::BSShadowLight* a_light, uint32_t a_frame);
	/** @brief True when taking a slice from this owner cannot remove a shadow that is on screen. */
	static bool IsLocalShadowSliceReclaimable(const LocalShadowCaster* a_owner, uint32_t a_frame);
	/** @brief Looks up the tracked caster entry for a light, or nullptr. */
	LocalShadowCaster* FindLocalShadowCaster(RE::BSShadowLight* a_light);
	/** @brief Flags a light as an engine shadow-mask light only when it owns one of the four mask channels. */
	static void TryAssignShadowMask(LightData& a_light, RE::BSShadowLight* a_shadowLight);
	/** @brief TryAssignShadowMask with the channel already read. */
	static void AssignShadowMask(LightData& a_light, uint32_t a_maskIndex);
	/** @brief Returns the shadow mask channel of a light, or NO_SHADOW_MASK_INDEX when it has none. */
	static uint32_t GetShadowMaskIndex(RE::BSShadowLight* a_shadowLight);
	/** @brief True when the engine rendered this light's shadow map this frame; maskIndex alone goes stale once a light is removed. */
	static bool IsShadowMapRendered(RE::ShadowSceneNode* a_shadowSceneNode, RE::BSShadowLight* a_shadowLight);
	/**
	 * @brief Engine light LOD fade (fLightLODStartFade to its end distance) for a light.
	 * @param a_distanceSquared Squared camera distance minus the light's squared radius, as the engine measures it.
	 */
	static float GetLightLODDimmer(float a_distanceSquared);

	/** @brief Adjusts the saturation of an RGB color value. */
	static inline float3 Saturation(float3 color, float saturation);
	/**
	 * @brief Checks whether a BSLight is valid (non-null and not hidden).
	 * @param a_light The light to validate.
	 * @return True if the light is valid for processing.
	 */
	static inline bool IsValidLight(RE::BSLight* a_light);
	/**
	 * @brief Checks whether a BSLight is a global (non-portal-strict) light.
	 * @param a_light The light to check.
	 * @return True if the light is global and not restricted to a portal.
	 */
	static inline bool IsGlobalLight(RE::BSLight* a_light);

	struct Settings
	{
		bool EnableParticleLights = true;
		bool EnableParticleLightsCulling = true;
		bool EnableLightsVisualisation = false;
		uint LightsVisualisationMode = 0;
		// The cache's shape follows these.
		CS::Setting<bool> EnableLocalShadows = false;
		CS::Setting<std::uint32_t> LocalShadowSlots = 16;
		CS::Setting<std::uint32_t> LocalShadowResolution = 0;
		uint LocalShadowSamples = 8;
		float LocalShadowFilterScale = 1.0f;

		// Light attach gate: skips the engine's per-frame attach walk for unchanged dynamic lights.
		bool SkipRedundantLightAttach = true;
	};

	uint clusterSize[3] = { 16 };

	/** @brief Updates near/far and the render size's cluster grid for this frame. */
	void UpdateClusterParameters();

	/**
	 * @brief Hands the frame's lights to the render graph, which culls them at the Prepass anchor. False outside graph mode,
	 * where the D3D11 dispatches run.
	 */
	bool CullOnRenderGraph(const eastl::vector<LightData>& a_lightsData);

	Settings settings;

	/** @brief Pre-geometry setup: initializes strict light data and determines the room index for the pass. */
	void BSLightingShader_SetupGeometry_Before(RE::BSRenderPass* a_pass);

	/** @brief Collects portal-strict point lights from the render pass into the strict light constant buffer. */
	void BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(RE::BSRenderPass* a_pass);

	/** @brief Post-geometry setup: uploads the strict light constant buffer to the GPU if changed. */
	void BSLightingShader_SetupGeometry_After(RE::BSRenderPass* a_pass);

	/** @brief The room numbers LightData::roomFlags holds (four 32-bit words). */
	static constexpr std::size_t kRoomNumbers = 128;
	/** @brief A reached room's number before UpdateLights gives it one. */
	static constexpr uint8_t kNoRoomNumber = 0xFF;
	eastl::hash_map<RE::NiNode*, uint8_t> roomNodes;  // each room a light reaches, by its number (kept while a light reaches it)
	eastl::hash_map<RE::NiNode*, uint8_t> nextRoomNodes;  // reused scratch; never invalidates the published mapping
	std::uint64_t roomMapGeneration = 0;

	/** @brief StrictLightData::RoomIndex for a geometry: its room's index this frame, or -1 outside rooms. */
	int GetRoomIndex(RE::NiAVObject* a_object) const;
	RE::NiNode* GetRoomNode(RE::NiAVObject* a_object) const;
	int GetRoomIndexForRoom(const RE::NiNode* a_room) const;
	std::uint64_t GetRoomMapGeneration() const { return roomMapGeneration; }

	/** @brief StrictLightData::ShadowBitMask for a lighting pass: the shadow mask channels of its shadow lights. */
	static uint GetShadowBitMask(const RE::BSRenderPass* a_pass);

	/** @brief Contains vtable hooks for BSLightingShader, BSEffectShader, and BSWaterShader geometry setup. */
	struct Hooks
	{
		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSEffectShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSWaterShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <int N>
		struct ValidLight
		{
			static bool thunk(RE::BSShaderProperty* a_property, RE::BSLight* a_light)
			{
				return func(a_property, a_light) && (a_light->portalStrict || !a_light->portalGraph || a_light->IsShadowLight());
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using ValidLight1 = ValidLight<1>;
		using ValidLight2 = ValidLight<2>;
		using ValidLight3 = ValidLight<3>;

		struct BSGeometry_Destroy
		{
			static void thunk(RE::BSGeometry* This);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct CalculateActiveShadowCasterLights
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderFirstPersonView
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShadowParabolicLight_UpdateCamera
		{
			static bool thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShadowFrustumLight_UpdateCamera
		{
			static bool thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The EnableLight call in CalculateActiveShadowCasterLights; enables a flickering caster at its pinned origin, as UpdateCamera renders it. */
		struct ShadowSceneNode_EnableLight
		{
			static void thunk(RE::ShadowSceneNode* This, RE::BSShadowLight* a_light);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install();
		/** @brief Installs the shadow caster rotation hooks; only called when local shadows are enabled at startup. */
		/** @brief a_rotation adds the caster rotation's hooks, which select the lights the engine draws. */
		static void InstallLocalShadows(bool a_rotation);
	};

	virtual bool IsCore() const override { return true; }

	/**
	 * @brief Calculates the effective radius of an inverse-square light based on its intensity and cutoff.
	 * @param intensity The light's intensity value.
	 * @param shadowCaster Whether the light casts shadows (uses a tighter cutoff).
	 * @param cutoffOverride Per-light cutoff override from the light form data.
	 * @param size The physical size of the light source.
	 * @return The computed light radius in game units.
	 */
	static float CalculateRadius(float intensity, bool shadowCaster, float cutoffOverride, float size);

	/**
	 * @brief Builds the LightData for a light from its runtime data, applying inverse-square parameters when flagged.
	 * @param bsLight The game's BSLight instance.
	 * @param niLight The underlying NiLight with runtime extension data.
	 * @return The populated LightData.
	 */
	LightData ProcessLight(RE::BSLight* bsLight, RE::NiLight* niLight, const PublishedLightValues* a_published = nullptr) const;

	/**
	 * @brief Computes the inverse-square attenuation at a given distance with smooth fade-out.
	 * @param distance Distance from the light source.
	 * @param radius The effective light radius.
	 * @param size The physical size of the light source.
	 * @return The attenuation factor in [0, 1].
	 */
	static float GetAttenuation(float distance, float radius, float size);

	/** @brief Hook that intercepts point light creation to inject inverse-square light extension data. */
	struct CreatePointLight
	{
		static RE::NiPointLight* thunk(RE::TESObjectLIGH* ligh, RE::TESObjectREFR* refr, RE::NiAVObject* root, bool forceDynamic, bool useLightRadius, bool affectRequesterOnly);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that overrides BSLight luminance calculation to use inverse-square attenuation. */
	struct BSLight_GetLuminance
	{
		static float thunk(RE::BSLight* bsLight, RE::NiPoint3* targetPosition, RE::NiLight* refLight);
		static inline REL::Relocation<decltype(thunk)> func;
	};

private:
	static constexpr float DefaultCutoff = 0.05f;
	static constexpr float DefaultShadowCasterCutoff = 0.022f;

	static constexpr float Scale = 0.8f;
	static constexpr float MetresToUnits = 70.f;
	static constexpr float MetresToUnitsSq = MetresToUnits * MetresToUnits;
	static constexpr float ScaledUnitsSq = Scale * MetresToUnitsSq;
	static constexpr float FadeZoneBase = 4.5f * Scale * MetresToUnits;

	static void SetExtLightData(RE::NiLight* niLight, const RE::TESObjectLIGH* ligh);

	static inline float SmoothStep(float edge0, float edge1, float x);

	// Keep vector register saves off the common non-particle path.
	[[msvc::noinline]] bool ShouldCullParticleLight(const RE::BSRenderPass* a_pass);
	VertexColorCacheEntry GetParticleLightConfig(const RE::BSRenderPass* a_pass);
	bool QueueParticleLight(const RE::BSRenderPass* a_pass, VertexColorCacheEntry& a_reference);
};

/** @brief LightLimitFix::CaptureLights' list. Forward-declared by the native driver, which hands it from its game half to its render half. */
struct LightLimitFixLights
{
	// The capture's snapshot id and its sample times by clock (Snapshot::PresentationClock's MainTime and LaneTime; 0 unknown): the
	// render half blends the positions to presentation time with them.
	std::uint64_t id = 0;
	std::array<double, 2> times{};
	std::vector<LightLimitFix::CapturedLight> lights;
	// The local shadow cache's caster tracking inputs, taken while its hooks are installed.
	bool casterInputs = false;
	std::vector<LightLimitFix::CapturedActor> actors;
	std::vector<LightLimitFix::CapturedShadowLight> shadowLights;
};
