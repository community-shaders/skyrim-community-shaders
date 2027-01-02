#pragma once

#include "Buffer.h"
#include "LightLimitFix/LocalShadowsPasses.h"
#include "OverlayFeature.h"
#include "Snapshot/Ticks.h"
#include "Utils/Setting.h"

#include <ORGModuleServices/Async/PublishedValue.h>

#include <array>
#include <atomic>
#include <memory>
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
		/** @brief The config named after a_texturePath's file, or null. Any thread: Load runs once, at start-up. */
		const ParticleLightConfig* Find(std::string_view a_texturePath) const;
	};

	struct ResolvedParticleLight
	{
		RE::NiPoint3 position;
		RE::NiColorA color;
		float radius;
	};

	ParticleLightConfigStore particleLightConfigs;
	const ParticleLightConfig* FindParticleLightConfig(const char* a_texturePath) const { return a_texturePath ? particleLightConfigs.Find(a_texturePath) : nullptr; }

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
		ShadowCaster = (1 << 3),  /**< Is a BSShadowLight, whether or not it has shadow data this frame. */
		LocalShadow = (1 << 4),   /**< Has a cached local shadow slice (localShadowIndex). */
		Lightning = (1 << 5),     /**< Current-frame source; excluded from fog's light history. */
		NoWater = (1 << 6),       /**< BSLight::affectWater is off, so water skips it. */
		ContactShadow = (1 << 7), /**< Casts local contact shadows (Screen Space Shadows). */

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

	/** @brief The engine's values of a light, before ProcessLight. */
	struct PublishedLightValues
	{
		RE::NiColor diffuse;
		float radius;
		float fade;
	};

	/** @brief A captured position without a presentation clock. */
	static constexpr std::uint8_t kNoClock = 0xFF;

	/**
	* @brief A scene light as the game half captured it for UpdateLights. Lights and rooms are keys, never read through on the
	* render side.
	*/
	struct CapturedLight
	{
		// LightData first, for its alignment.
		LightData data{};
		RE::BSLight* light = nullptr;
		RE::NiPoint3 position{};
		float lodDimmer = 0.0f;
		float lightRadius = 0.0f;  // NiLight radius.x
		bool global = false;       // IsGlobalLight: no rooms
		bool shadowLight = false;
		bool frustum = false;
		bool lodFade = false;     // BSLight::lodFade: the light dims with its distance from the eye
		bool affectWater = true;  // BSLight::affectWater: off, water skips the light
		// The clock of the position (Simulation::Publication::Clock): Lane from a scene record, Main for a light read live.
		std::uint8_t clock = kNoClock;
		std::vector<RE::NiNode*> rooms;  // the rooms and portal nodes the light reaches
		// The local contact shadows' values, without flicker. Radius 0: the light casts none.
		float contactRadius = 0.0f;
		float contactRestScale = 1.0f;  // from the captured fade to its average
		RE::NiPoint3 contactRest{};     // the rest position of a light that jitters (contactPinned)
		bool contactPinned = false;
	};

	/** @brief An actor the caster tracking weighs lights by: the player or a high process actor with 3D. */
	struct CapturedActor
	{
		RE::NiPoint3 position{};
		RE::FormID formID = 0;
		bool dead = false;
		bool player = false;  // on the main clock; every other actor is on the lane's
	};

	/** @brief An active shadow light for the caster tracking. Its pointers are keys only. */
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

	/** @brief Game side: the scene's lights for this update's render half, with a_snapshot's sample times for the blend. */
	std::shared_ptr<const LightLimitFixLights> CaptureLights(const Snapshot::FrameSnapshot& a_snapshot);

	static constexpr uint32_t SHADOW_MASK_CHANNEL_COUNT = 4;
	static constexpr uint32_t MIN_LOCAL_SHADOW_SLOTS = 4;
	static constexpr uint32_t MAX_LOCAL_SHADOW_SLOTS = 64;
	static constexpr uint32_t LOCAL_SHADOW_EVICT_AGE = 120;
	static constexpr uint32_t LOCAL_SHADOW_CAMERA_HOLD_FRAMES = 60;
	/** @brief Frames a caster stays on screen after its light sphere leaves the view frustum. */
	static constexpr uint32_t LOCAL_SHADOW_SCREEN_HOLD_FRAMES = 30;
	static constexpr float LOCAL_SHADOW_FADE_IN_FRAMES = 10.0f;
	static constexpr uint32_t LOCAL_SHADOW_STATIC_STARVE_FRAMES = 60;
	/** @brief See NoteStarvedLocalShadowCasters. */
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
	static constexpr float LOCAL_SHADOW_MAX_FRAME_TIME = 0.1f;

	struct alignas(16) LocalShadowData
	{
		float4x4 ShadowProj;
		float4 Params;
		float4 Params2;
		float4 Origin;
	};
	STATIC_ASSERT_ALIGNAS_16(LocalShadowData);

	/** @brief Per-light bookkeeping for the local shadow cache and the caster rotation. */
	struct LocalShadowCaster
	{
		RE::BSShadowLight* light = nullptr;
		RE::NiLight* niLight = nullptr;
		int32_t slice = -1;
		uint32_t lastSeenFrame = 0;
		uint32_t lastEligibleFrame = 0;
		uint32_t lastRenderedFrame = 0;
		uint32_t lastOnScreenFrame = 0;
		/** @brief First render into the current slice, which starts the light's fade-in. */
		uint32_t shadowReadyFrame = 0;
		/** @brief Frame Drawcall Limit Fix's game half refused the light. */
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
		uint32_t lastRenderedStep = 0;  // localShadowStep at the last copy
		float intervalEma = 1.0f;       // the snapshots from one copy to the next, averaged
		bool hidden = false;
		bool dynamic = false;
		LocalShadowData lookup{};  // of the cached map, with an absolute projection
	};

	void AddParticleLightsToBuffer(eastl::vector<LightData>& a_lightsData);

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
		uint pad0;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;
	};
	STATIC_ASSERT_ALIGNAS_16(StrictLightDataCB);

	/** @brief For draws without lights of their own: water and precipitation copy it. */
	StrictLightDataCB strictLightData;

	bool lightsVisualisationDefine = false;  ///< LLFDEBUG is in the compile defines.

	std::uint32_t lightCount = 0;
	/// Larger lights fill a room rather than burn in one spot. Pillars and walls would cast their contact shadows, which
	/// come and go as the caster crosses the edge of the screen. A forge has 512.
	static constexpr float CONTACT_MAX_LIGHT_RADIUS = 768.0f;
	struct ContactLight
	{
		float3 position;  ///< Relative to eyePositionCached; the rest position of a flickering light
		float radius;     ///< At rest, without flicker
		float intensity;  ///< At rest, without flicker
	};
	struct AverageFade
	{
		float fade;
		bool seen;  ///< In this capture
	};
	eastl::hash_map<const RE::NiLight*, AverageFade> contactLightFades;  ///< Owned by ReadLights' thread.
	std::vector<ContactLight> contactLights;                             ///< This frame's lights flagged LightFlags::ContactShadow. Render owner.
	std::uint32_t particleLightCount = 0;

	RE::NiPoint3 eyePositionCached{};
	// The squared distances the frame's lights fade between (LightLimitFixLights).
	float lightFadeStart = 0.0f;
	float lightFadeEnd = 0.0f;
	/** @brief Sets up the light culling and the local shadow cache on the render graph. */
	virtual void SetupResources() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual void Reset() override;

	/** @brief Draws the ImGui settings UI for light limit fix configuration and debug visualization. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	/** @brief Draws the debug overlay warning when light visualization is enabled. */
	virtual void DrawOverlay() override;
	/** @brief Returns whether the debug overlay should be displayed. */
	virtual bool IsOverlayVisible() const override { return settings.EnableLightsVisualisation; }

	/** @brief Installs the light attach gate and the inverse-square light creation and luminance hooks. */
	virtual void PostPostLoad() override;
	/** @brief Unlocks the vanilla magic light limit on data load. */
	virtual void DataLoaded() override;
	/**
	 * @brief Sets the world-space position of a light relative to the cached eye position.
	 * @param a_light The light data struct to update.
	 * @param a_initialPosition The light's world-space position.
	 */
	void SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition);
	/** @brief Render half: builds the frame's light list from the captured lights and stages the culling. */
	void UpdateLights();
	/** @brief The shadow scene node's active lights, for the capture. */
	void ReadLights(RE::ShadowSceneNode* a_node, std::vector<CapturedLight>& a_out);
	/** @brief Fills a light's local contact shadow values. a_fade: the engine's fade of the light, before ProcessLight's scale. */
	void ReadContactLight(CapturedLight& a_out, RE::BSLight& a_light, RE::NiLight& a_niLight, float a_fade);

	/** @brief The caster tracking's inputs, for the capture. */
	static void ReadCasterInputs(RE::ShadowSceneNode* a_node, std::vector<CapturedActor>& a_actors, std::vector<CapturedShadowLight>& a_lights);
	virtual void Prepass() override;
	/** @brief Stages the copies of the shadow maps the frame just drew into the local shadow cache. */
	virtual void EarlyPrepass() override;

	eastl::vector<LocalShadowCaster> localShadowCasters;
	ankerl::unordered_dense::map<RE::BSShadowLight*, uint32_t> localShadowCasterLookup;
	eastl::vector<RE::BSShadowLight*> localShadowSliceOwner;
	/** @brief An actor in the newest snapshot, and how far it moved to it. */
	struct LocalShadowActorStep
	{
		RE::NiPoint3 position;
		float speed = 0.0f;
	};

	eastl::vector<LocalShadowActorStep> localShadowActors;
	ankerl::unordered_dense::map<RE::FormID, LocalShadowActorStep> localShadowActorHistory;
	ankerl::unordered_dense::map<RE::FormID, LocalShadowActorStep> localShadowActorHistoryNext;
	Snapshot::UpdateTick localShadowActorTick;  // the snapshot the actors' history last stepped for
	float localShadowStepSeconds = 0.0f;        // the game seconds of that step, kept while the snapshot repeats
	uint32_t localShadowStep = 0;               // counts those steps: a copy's age in the unit the actors' speeds are in
	/** @brief Whether local shadows were on at start-up, the only time their cache can be set up. */
	bool localShadowsAtStartup = false;
	/** @brief The render pick has tracked this frame's casters already. */
	bool localShadowTrackedForPick = false;
	org::async::PublishedValue<const std::vector<const RE::BSShadowLight*>> localShadowRotation;
	uint32_t localShadowFrame = 0;
	uint32_t localShadowCopyFrame = 0;  // the last with copies asked for (CopyLocalShadowMaps)
	RE::NiPoint3 localShadowCameraPosition{};

	LocalShadowsPasses::Shape localShadowShape;  // the adopted cache's (FollowLocalShadowGraph). Render thread
	std::atomic<bool> localShadowCacheActive = false;
	eastl::vector<LocalShadowData> localShadowFrameData;

	uint32_t localShadowStatTracked = 0;
	uint32_t localShadowStatCached = 0;
	uint32_t localShadowStatRendered = 0;

	bool IsLocalShadowsEnabled() const { return settings.EnableLocalShadows && localShadowsAtStartup; }
	/** @brief Any thread. True when the adopted frame revision has a cache. From EarlyPrepass on, the frame then publishes it and its slot data. */
	bool IsLocalShadowCacheActive() const { return localShadowCacheActive.load(std::memory_order_relaxed); }
	/**
	 * @brief The cache's resolution for the setting (0 matches the engine). The engine's resolution over it is a power of two,
	 * since LocalShadowCopyCS tree-reduces.
	 */
	static uint32_t LocalShadowResolutionFor(uint32_t a_setting, uint32_t a_engineResolution);
	/**
	 * @brief Render thread: how to look up the maps this frame drew for the local lights, by shadow mask channel. A channel with
	 * no drawn light is zero. Params2.z is the light's slice of kSHADOWMAPS, and Params2.w that array's texel size.
	 */
	static std::array<LocalShadowData, SHADOW_MASK_CHANNEL_COUNT> DrawnShadowLights();
	/** @brief Draws the experimental local shadow settings. */
	void DrawLocalShadowSettings();
	void DrawLightAttachSettings();
	/** @brief True when the caster was in range within the camera hold window. */
	static bool IsLocalShadowCasterInView(const LocalShadowCaster& a_caster, uint32_t a_frame);
	/** @brief True when the caster's light sphere touched the view frustum within the screen hold window. */
	static bool IsLocalShadowCasterOnScreen(const LocalShadowCaster& a_caster, uint32_t a_frame) { return a_frame - a_caster.lastOnScreenFrame <= LOCAL_SHADOW_SCREEN_HOLD_FRAMES; }
	/** @brief Video memory of one cache slice; the cache format is always R16_UNORM or R32_FLOAT. */
	static uint64_t GetLocalShadowSlotBytes(const LocalShadowsPasses::Shape& a_shape) { return static_cast<uint64_t>(a_shape.resolution) * a_shape.resolution * (a_shape.format == DXGI_FORMAT_R16_UNORM ? 2 : 4); }
	/** @brief Ramps from near 0 to 1 over LOCAL_SHADOW_FADE_IN_FRAMES after the caster's slot was first filled. */
	static float GetLocalShadowFadeIn(const LocalShadowCaster& a_caster, uint32_t a_frame) { return std::min(static_cast<float>(a_frame - a_caster.shadowReadyFrame + 1) / LOCAL_SHADOW_FADE_IN_FRAMES, 1.0f); }

	/**
	 * @brief Scores every tracked caster and gives in a_order, unsorted, those that may draw: newcomers only while there are
	 * slices for them. True when the cache has a slice a newcomer may take.
	 */
	bool ScoreLocalShadowCasters(eastl::vector<uint32_t>& a_order);
	/**
	 * @brief Puts the best a_capacity casters of a_order first and returns how many there are. A static caster starved of renders
	 * is swapped in when only actor-lit ones would draw.
	 */
	size_t PickLocalShadowCasters(eastl::vector<uint32_t>& a_order, size_t a_capacity);
	/** @brief Warns once per light that stays on screen for LOCAL_SHADOW_STARVED_FRAMES with no cached map while a_admissionOpen. */
	void NoteStarvedLocalShadowCasters(bool a_admissionOpen);
	/**
	 * @brief Render thread, between EarlyPrepass and the light update: whether a_light is lit from its cached map, so nothing reads
	 * its channel of the shadow mask. False while the lights visualisation, which can show the mask, is on.
	 */
	bool LitFromLocalShadowCache(const RE::BSShadowLight* a_light);
	/**
	 * @brief Render thread: starts the cache's frame and picks at most a_room lights to draw: a_required (the focus host, which always
	 * draws), then the best of a_candidates, the ones the drawn camera sees. a_refused are the lights the game half refused. False
	 * without a cache (local shadows off, or no slots).
	 */
	bool PickDCLFLocalShadowLights(std::span<const RE::BSShadowLight* const> a_candidates, std::span<const RE::BSShadowLight* const> a_required,
		std::span<const RE::BSShadowLight* const> a_refused, uint32_t a_room, std::vector<const RE::BSShadowLight*>& a_out);
	/** @brief Render thread, after the frame's copies: publishes LocalShadowRotation(). */
	void PublishLocalShadowRotation();
	/** @brief Any thread: the shadow lights the next pick would draw, best first, as keys. Null without a cache. */
	std::shared_ptr<const std::vector<const RE::BSShadowLight*>> LocalShadowRotation() const { return localShadowRotation.Load(); }
	/**
	 * @brief Starts the cache's frame: follows the adopted cache, tracks the scene's shadow lights and drops those that left.
	 * False when there is no cache this frame.
	 */
	bool TrackLocalShadowCasters();
	/** @brief Movement amplitude of a light whose LIGH flickers or pulses, 0 otherwise. Slow flicker never moves the light, and the sign of the LIGH value is ignored. */
	static float GetFlickerAmplitude(RE::NiLight* a_niLight);
	/** @brief The parent node a flickering light jitters around, which its shadow renders from. False, with a_position kept, for any other light. */
	static bool GetShadowRestPosition(RE::NiLight& a_niLight, RE::NiPoint3& a_position);
	/** @brief Factor from a light's current brightness to its average over the last seconds, which evens out flicker. Call once per capture and light. */
	float GetFlickerRestScale(const RE::NiLight* a_niLight, float a_fade);
	/** @brief Stages the copies of the local shadow maps this frame drew into the cache, and every slot's lookup data. */
	void CopyLocalShadowMaps();
	/**
	 * @brief Takes the adopted revision's cache shape. A new shape holds none of the old slices, so it forgets every slice
	 * assignment.
	 */
	void FollowLocalShadowGraph();
	/** @brief Finds a free cache slice or reclaims the least recently rendered reclaimable one; an actor-lit caster may take the least important static caster's slice. */
	int32_t AcquireLocalShadowSlice(RE::BSShadowLight* a_light, uint32_t a_frame);
	/** @brief True when taking a slice from this owner cannot remove a shadow that is on screen. */
	static bool IsLocalShadowSliceReclaimable(const LocalShadowCaster* a_owner, uint32_t a_frame);
	/** @brief Looks up the tracked caster entry for a light, or nullptr. */
	LocalShadowCaster* FindLocalShadowCaster(RE::BSShadowLight* a_light);
	/** @brief The light's caster when the cache has a map of it, which then replaces the shadow mask. Else nullptr. */
	const LocalShadowCaster* FindCachedLocalShadow(RE::BSShadowLight* a_light);
	/**
	 * @brief Engine light LOD fade (fLightLODStartFade to its end distance) for a light.
	 * @param a_distanceSquared Squared camera distance minus the light's squared radius, as the engine measures it.
	 */
	float GetLightLODDimmer(float a_distanceSquared) const;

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
		CS::Setting<bool> EnableParticleLights = true;
		CS::Setting<bool> EnableParticleLightsCulling = true;
		bool EnableLightsVisualisation = false;
		uint LightsVisualisationMode = 0;  // 0 the clustered light count, 1 the shadow mask
		// The cache's shape follows these.
		CS::Setting<bool> EnableLocalShadows = false;
		CS::Setting<std::uint32_t> LocalShadowSlots = 16;
		CS::Setting<std::uint32_t> LocalShadowResolution = 0;
		uint LocalShadowSamples = 8;
		float LocalShadowFilterScale = 1.0f;

		// Light attach gate: skips the engine's per-frame attach walk for unchanged dynamic lights.
		bool SkipRedundantLightAttach = true;
	};

	Settings settings;

	/** @brief The room numbers LightData::roomFlags holds (four 32-bit words). */
	static constexpr std::size_t kRoomNumbers = 128;
	/** @brief A reached room's number before UpdateLights gives it one. */
	static constexpr uint8_t kNoRoomNumber = 0xFF;
	eastl::hash_map<RE::NiNode*, uint8_t> roomNodes;      // each room a light reaches, by its number (kept while a light reaches it)
	eastl::hash_map<RE::NiNode*, uint8_t> nextRoomNodes;  // reused scratch; never invalidates the published mapping
	std::size_t nextRoomNumber = 0;                       // where the search for a free number starts
	std::uint64_t roomMapGeneration = 0;

	/** @brief The room a_object is under, or null. Reads the engine, on the game thread. */
	RE::NiNode* GetRoomNode(RE::NiAVObject* a_object) const;
	/** @brief StrictLightData::RoomIndex for a room: its number this frame, or -1 for null and for a room no light reaches. Render thread. */
	int GetRoomIndexForRoom(const RE::NiNode* a_room) const;
	std::uint64_t GetRoomMapGeneration() const { return roomMapGeneration; }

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
	static constexpr float InverseSquareFadeScale = 4.0f;  // Rendered intensity of an inverse-square light per unit of fade
	static constexpr float DefaultCutoff = 0.05f;
	static constexpr float DefaultShadowCasterCutoff = 0.022f;

	static constexpr float Scale = 0.8f;
	static constexpr float MetresToUnits = 70.f;
	static constexpr float MetresToUnitsSq = MetresToUnits * MetresToUnits;
	static constexpr float ScaledUnitsSq = Scale * MetresToUnitsSq;
	static constexpr float FadeZoneBase = 4.5f * Scale * MetresToUnits;

	static void SetExtLightData(RE::NiLight* niLight, const RE::TESObjectLIGH* ligh);

	/** @brief Makes the engine's minimum fade for attaching a light account for InverseSquareFadeScale. */
	static void PatchMinimumFade();

	static inline float SmoothStep(float edge0, float edge1, float x);
};

/** @brief LightLimitFix::CaptureLights' list. Forward-declared by the native driver, which hands it from its game half to its render half. */
struct LightLimitFixLights
{
	// The capture's snapshot id and its sample times by clock (Snapshot::PresentationClock's MainTime and LaneTime; 0 unknown): the
	// render half blends the positions to presentation time with them.
	std::uint64_t id = 0;
	std::array<double, 2> times{};
	std::vector<LightLimitFix::CapturedLight> lights;
	// The engine's light LOD fade: the squared distances it starts and ends at.
	float lightFadeStart = 0.0f;
	float lightFadeEnd = 0.0f;
	// fPoissonRadiusScale:Display, the filter radius of the engine's shadow maps.
	float poissonRadiusScale = LightLimitFix::LOCAL_SHADOW_DEFAULT_POISSON_RADIUS;
	// The local shadow cache's caster tracking inputs, taken when local shadows were on at start-up.
	bool casterInputs = false;
	std::vector<LightLimitFix::CapturedActor> actors;
	std::vector<LightLimitFix::CapturedShadowLight> shadowLights;
};
