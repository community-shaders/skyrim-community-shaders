#pragma once

#include "Buffer.h"
#include "Utils/VersionedRelocation.h"

#include <numbers>

struct GrassCollision : Feature
{
public:
	virtual inline std::string GetName() override { return "Grass Collision"; }
	virtual std::string GetDisplayName() override { return T("feature.grass_collision.name", "Grass Collision"); }
	virtual inline std::string GetShortName() override { return "GrassCollision"; }
	virtual inline std::string_view GetShaderDefineName() override { return "GRASS_COLLISION"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kGrass; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.grass_collision.description", "Enables dynamic grass interactions where grass bends and moves in response to actors walking through it, creating more immersive environmental reactions."),
			{ T("feature.grass_collision.key_feature_1", "Real-time grass deformation from actor movement"),
				T("feature.grass_collision.key_feature_2", "Collision detection for up to 256 simultaneous interactions"),
				T("feature.grass_collision.key_feature_3", "Dynamic tracking of actor positions for grass response"),
				T("feature.grass_collision.key_feature_4", "Performance-optimized collision calculation"),
				T("feature.grass_collision.key_feature_5", "Seamless integration with existing grass rendering") } };
	};

	/** @brief Returns true only for Grass shader type. */
	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	/** @brief Dispatches the collision update compute shader to write actor collision data into the collision texture. */
	void UpdateCollisionTexture();
	/** @brief Binds collision constants and texture to the vertex stage. */
	void BindGrassShaderResources(ID3D11DeviceContext* context) const;
	/** @brief Binds collision data to the blade generator at b11/t100. */
	void BindProceduralGrassGenerationResources(ID3D11DeviceContext* context) const;

	struct Settings
	{
		bool EnableGrassCollision = 1;
		bool TrackRagdolls = 1;
		bool EnableBlur = 1;
		// Grass wind: lean along the shared Wind service direction, and sway harder with storminess (0 = off).
		bool WindFollowShared = true;
		float WindStormBoost = 1.0f;
		// Gusts: 0 = off.
		float WindGustStrength = 1.0f;
		// Flutter: fast shaking of the grass during gusts. Strength 0 = off; speed in shakes per second.
		float WindFlutterStrength = 0.2f;
		float WindFlutterSpeed = 2.5f;
		// Share of the rolling ripple left in a full storm (1 = unchanged); storms are then mostly gusts and flutter.
		float WindStormRipple = 0.30f;
		// Storm waves: extra speed (0 = vanilla speed) and how irregular their length and height are (0 = regular).
		float WindStormWaveSpeed = 1.0f;
		float WindStormWaveVariation = 0.5f;
		// Gust front: the gust sweeps across the land along the wind at this speed (world units per second). Off = everywhere at once.
		bool WindGustFront = true;
		float WindFrontSpeed = 1200.0f;  // world units per second, at least kMinFrontSpeed
	};

	struct alignas(16) BoundingBoxPacked
	{
		float2 MinExtent = { 0, 0 };
		float2 MaxExtent = { 0, 0 };
		uint IndexStart = 0;
		uint IndexEnd = 0;
		float2 pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(BoundingBoxPacked);

	struct alignas(16) PerFrame
	{
		float2 PosOffset;              // cell origin in camera model space
		DirectX::XMUINT2 ArrayOrigin;  // xy: array origin (clipmap wrapping)

		DirectX::XMINT2 ValidMargin;
		float TimeDelta;
		uint BoundingBoxCount;

		float CameraHeightDelta;
		float3 pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	Settings settings;

	ConstantBuffer* perFrame = nullptr;

	eastl::unique_ptr<Buffer> collisionBoundingBoxes = nullptr;
	eastl::unique_ptr<Buffer> collisionInstances = nullptr;

	eastl::vector<BoundingBoxPacked> queuedBoundingBoxes;
	eastl::vector<float4> queuedCollisions;

	/** @brief Releases the cached collision update compute shader so it can be recompiled. */
	virtual void ClearShaderCache() override;

	/** @brief Returns the collision update compute shader, compiling it on first use. */
	ID3D11ComputeShader* GetCollisionUpdateCS();
	ID3D11ComputeShader* collisionUpdateCS;

	Texture2D* collisionTexture = nullptr;
	Texture2D* collisionTileMask = nullptr;

	/** @brief Creates the collision texture, structured buffers for bounding boxes and collision instances. */
	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI for grass collision options. */
	virtual void DrawSettings() override;
	/** @brief Draws the Wind section of the settings page. */
	void DrawWindSettings();
	/**
	 * @brief Gathers collision shapes from nearby actors and queues them for GPU upload.
	 *
	 * Sorted by distance, limited to MAX_BOUNDING_BOXES actors with up to
	 * MAX_COLLISIONS_PER_BOUNDING_BOX shapes each.
	 */
	void QueueCollisions();
	/** @brief Uploads queued collision data and updates the collision texture once per frame. */
	void UpdateCollisionData();
	/**
	 * @brief Updates the collision data and binds it to the grass vertex shader.
	 *
	 * Called from the grass shader setup geometry hook.
	 */
	void Update();
	/** @brief Binds the collision constants and tile mask to the culling shader. */
	void BindCullCollisionResources(ID3D11DeviceContext* context) const;

	/** @brief Direction grass leans: the shared wind's, or the engine's when the setting or the feature is off. */
	[[nodiscard]] float2 GetWindDirection(float2 a_engineDirection) const;
	/** @brief Grass wind strength multiplier: 1 in calm weather, up to 1 + Storm Sway Boost in a full storm. */
	[[nodiscard]] float GetWindSwayScale() const;

	/** @brief Updates the grass wind constants for this cull; Grass Optimizations calls it for every cull. */
	void UpdateWindConstants(const RE::NiPoint3& eyePosition);
	/** @brief Binds the grass wind constants at b2 for the Grass Optimizations culling shader. */
	void BindWindConstants(ID3D11DeviceContext* context) const;
	/** @brief Advances the storm wave time by the grass wave's own time step. */
	void AdvanceStormTime(float a_step);
	/** @brief Storm wave time now (x) and last frame (y) for a bucket, wrapped into [-kStormTimerWrap / 2, kStormTimerWrap / 2). */
	[[nodiscard]] float2 GetStormTimers(float a_timeBase, float a_prevTimeBase, float a_wavePeriod) const;

	// Gust envelope samples for the gust front: this many, spanning +/- this many seconds around now. Matches GustTable in GrassWind.hlsli.
	static constexpr uint32_t kGustTableSize = 64;
	static constexpr float kGustTableHalfWindow = 8.0f;
	// The shader hard-codes these two numbers in its table lookup (GrassWind.hlsli); change both together.
	static_assert(kGustTableSize == 64 && kGustTableHalfWindow == 8.0f, "GustTable in GrassWind.hlsli must match");
	// The table covers +/- kGustTableHalfWindow seconds, so grass further downwind than speed x that window would all read the table's end.
	// 800 units per second covers 6400 units each way; the default grass range is about 8000.
	static constexpr float kMinFrontSpeed = 800.0f;
	/** @brief Time offset in seconds of gust table sample i, from -kGustTableHalfWindow to +kGustTableHalfWindow. */
	static constexpr float GustTableOffset(uint32_t i)
	{
		return -kGustTableHalfWindow + (2.0f * kGustTableHalfWindow) * static_cast<float>(i) / static_cast<float>(kGustTableSize - 1);
	}

	// Every sine in StormWindScalar (GrassWind.hlsli) repeats every 200 pi of its timer, so wrapping there is seamless.
	static constexpr double kStormTimerWrap = 200.0 * std::numbers::pi;

	// Matches GrassWindParams in GrassWind.hlsli.
	struct alignas(16) GrassWindCB
	{
		// Gust strength setting, 0-2: scales the gust envelope the shader looks up per instance.
		float gust;
		// Flutter gain (strength and rain; the storm gust peak is divided out): the shake is this times the gust at the instance. Phase now and last frame in radians.
		float flutter;
		float flutterPhase;
		float flutterPrevPhase;

		// Gust front: wind direction (unit) and seconds of delay per world unit along it. 0 = the gust reaches everything at once.
		float frontDir[2];
		float frontSecondsPerUnit;
		// Scale of the rolling ripple, 0-1 (lowered in storms).
		float rippleScale;

		// The gust envelope at now + (-kGustTableHalfWindow .. +kGustTableHalfWindow) seconds, kGustTableSize samples.
		float gustTable[kGustTableSize];

		// Storm waves: weight 0-1 (storminess) and irregularity 0-1. The storm wave time is per bucket.
		float stormWave;
		float stormVariation;
		// Last frame's time in seconds: the shader reads last frame's gust this far back in the table (0 = same as now).
		float gustPrevSeconds;
		float pad1;
	};
	STATIC_ASSERT_ALIGNAS_16(GrassWindCB);
	static_assert(sizeof(GrassWindCB) == 304 && offsetof(GrassWindCB, gustTable) == 32 && offsetof(GrassWindCB, gustPrevSeconds) == 296);

	std::unique_ptr<ConstantBuffer> windCB;

	// Extra storm wave time, now and last frame.
	double stormTimeExtra = 0.0;
	double stormTimeExtraPrev = 0.0;
	// Seconds the gust table was shifted by the camera's distance along the front (UpdateWindConstants); the settings readout uses the same shift.
	float frontCameraDelay = 0.0f;
	// The camera's travel along the front, in seconds of delay, and where it was last measured.
	double frontTravelDelay = 0.0;
	RE::NiPoint3 frontEyePosition{};

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Installs the BSGrassShader and main update hooks after all plugins have loaded. */
	virtual void PostPostLoad() override;

	struct Hooks
	{
		struct BSGrassShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct MainUpdate_QueueCollisions
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_vfunc<0x6, BSGrassShader_SetupGeometry>(RE::VTABLE_BSGrassShader[0]);
			stl::write_thunk_call<MainUpdate_QueueCollisions>(REL::RelocationID(35565, 36564).address() + Util::VersionedRelocation::Select(0x748, 0xC26, 0xC38));
			logger::info("[GRASS COLLISION] Installed hooks");
		}
	};
};
