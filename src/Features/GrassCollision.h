#pragma once

#include "Buffer.h"
#include "Features/GrassCollision/GrassFrame.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

#include <numbers>
#include <optional>

struct GrassCollision : Feature
{
public:
	GrassCollision();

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

	struct Settings
	{
		CS::Setting<bool> EnableGrassCollision = true;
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
		float WindFrontSpeed = 1200.0f;
	};

	struct alignas(16) BoundingBoxPacked
	{
		float2 MinExtent = { 0, 0 };
		float2 MaxExtent = { 0, 0 };
		uint IndexStart = 0;
		uint IndexEnd = 0;
		float2 pad0 = { 0, 0 };
	};
	STATIC_ASSERT_ALIGNAS_16(BoundingBoxPacked);

	using PerFrame = GrassShared::CollisionConstants;

	Settings settings;

	/** @brief The bodies of the actors near the camera, relative to the drawn eye. */
	struct Colliders
	{
		std::vector<BoundingBoxPacked> boxes;  // an actor's
		std::vector<float4> spheres;           // the shapes the boxes index: centre and radius
	};

	/** @brief At this render's presentation time. Empty while the setting is off. Render owner. */
	static const Colliders& DrawnColliders();

	/** @brief Game thread, at each capture: lets go of the body lists that the actors' threads no longer use. */
	static void PruneBodies(Snapshot::Builder& a_builder);

	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI for grass collision options. */
	virtual void DrawSettings() override;
	/** @brief Draws the Wind section of the settings page. */
	void DrawWindSettings();

	/**
	 * @brief The constants of the newest update, for the depth commit's grass, later in the render. They place the texture's cells, so with an
	 * older render's values the grass would bend ahead of a moving player. Render thread.
	 */
	std::optional<PerFrame> drawn;

	using GrassWindCB = GrassShared::WindConstants;
	/** @brief Steps the wind. Once per drawn frame. */
	GrassWindCB StepWindConstants(const RE::NiPoint3& eyePosition);
	/** @brief StepWindConstants and the rest of the wind, for the grass draws. False without this feature. Render thread. */
	bool StepSharedWind(const RE::NiPoint3& a_eye, float a_waveStep, GrassShared::WindFrame& a_out);
	/** @brief Advances the storm wave time by the grass wave's own time step. */
	void AdvanceStormTime(float a_step);

	// Gust envelope samples for the gust front, over +/- this many seconds around now (GrassWind.hlsli, GustSample).
	static constexpr uint32_t kGustTableSize = GrassShared::kGustSamples;
	static constexpr float kGustTableHalfWindow = 8.0f;
	// The shader hard-codes these two numbers in its table lookup (GrassWind.hlsli); change both together.
	static_assert(kGustTableSize == 64 && kGustTableHalfWindow == 8.0f, "the gust lookup in GrassWind.hlsli must match");
	// The table covers +/- kGustTableHalfWindow seconds, so grass further downwind than speed x that window would all read the table's end.
	// 800 units per second covers 6400 units each way; the default grass range is about 8000.
	static constexpr float kMinFrontSpeed = 800.0f;
	/** @brief Time offset in seconds of gust table sample i, from -kGustTableHalfWindow to +kGustTableHalfWindow. */
	static constexpr float GustTableOffset(uint32_t i)
	{
		return -kGustTableHalfWindow + (2.0f * kGustTableHalfWindow) * static_cast<float>(i) / static_cast<float>(kGustTableSize - 1);
	}

	// Extra storm wave time, now and last frame.
	double stormTimeExtra = 0.0;
	double stormTimeExtraPrev = 0.0;
	// How far the camera's distance along the front shifted the gust table, in seconds (StepWindConstants).
	float frontCameraDelay = 0.0f;
	// The camera's travel along the front, in seconds of delay, and where it was last measured.
	double frontTravelDelay = 0.0;
	RE::NiPoint3 frontEyePosition{};
	double windSeconds = -1.0;  // at the last StepWindConstants

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual void PostPostLoad() override;
};
