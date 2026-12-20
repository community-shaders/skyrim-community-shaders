#pragma once

#include "Feature.h"

#include <array>

/**
 * @brief Cheaper and steadier sun shadow cascades built on the engine's own shadow maps.
 *
 * Cached cascades are fitted to a texel-snapped bounding sphere of their view slice, drawn with a
 * margin around it and then reused across frames while the margin still covers the slice and the
 * sun has turned less than about a texel. A reused cascade is neither culled nor drawn and keeps
 * the light transform it was drawn with, so the shadow mask and every `t98` consumer stay
 * consistent with its depth.
 * Casters smaller than a few texels of the cascade they would be drawn into are dropped.
 */
struct ShadowCascades final : Feature
{
	std::string GetName() override { return "Shadow Cascades"; }
	std::string GetShortName() override { return "ShadowCascades"; }
	std::string GetDisplayName() override { return T("feature.shadow_cascades.name", "Shadow Cascades"); }
	std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;

	/** @brief Cascades the engine draws for the sun at most (`iNumSplits`). */
	static constexpr uint32_t kMaxCascades = 3;

	struct Settings
	{
		/** Fit the nearest cascade to a stable sphere too: removes its shimmer, costs near resolution. */
		bool StableNearCascade = true;
		/** Frames each cascade may be reused before it is redrawn; 0 draws it every frame. */
		std::array<uint32_t, kMaxCascades> MaxReuseFrames = { 0, 8, 16 };
		/** Extra half extent drawn around a reused cascade, as a fraction of its sphere radius. */
		float ReuseMargin = 0.15f;
		/** Smallest caster diameter, in texels of each cascade, that is still drawn into it. */
		std::array<float, kMaxCascades> MinCasterTexels = { 0.0f, 2.0f, 3.0f };
	} settings;

	void RestoreDefaultSettings() override;
	void LoadSettings(json& o_json) override;
	void SaveSettings(json& o_json) override;
	void DrawSettings() override;
	bool HasDebugSection() const override { return true; }
	void DrawDebugSection() override;
	void PostPostLoad() override;
	void OnSceneTransitionReset(bool opening) override;

	/**
	 * @brief Called before the engine draws one sun cascade; skips it when it is reused this frame.
	 * @param light The shadow light drawing the cascade.
	 * @param desc The cascade's descriptor.
	 * @param renderedCount The engine's shadow map counter, advanced as a drawn cascade would.
	 * @return True when the cascade was skipped and must not be drawn.
	 */
	bool TrySkipCascade(const RE::BSShadowDirectionalLight* light, RE::BSShadowLight::ShadowmapDescriptor& desc, uint32_t& renderedCount);

	/**
	 * @brief Called after the engine drew one sun cascade; keeps its light transform for reuse.
	 * @param light The shadow light that drew the cascade.
	 * @param desc The cascade's descriptor.
	 */
	void CascadeDrawn(const RE::BSShadowDirectionalLight* light, const RE::BSShadowLight::ShadowmapDescriptor& desc);

	/**
	 * @brief Reports whether a caster is too small to draw into the sun cascade an accumulator fills.
	 * @param geometry The caster.
	 * @param accumulator The shadow map accumulator collecting it.
	 */
	bool CullsCaster(const RE::BSGeometry* geometry, const RE::BSShaderAccumulator* accumulator) const;

private:
	/** @brief The bounding sphere of one cascade's view slice in the light camera's basis. */
	struct Fit
	{
		float u = 0, v = 0, w = 0;  // sphere centre along the light camera's right, up and view axes
		float radius = 0;
	};

	/** @brief A cascade's last drawn placement and reuse bookkeeping. */
	struct CascadeState
	{
		bool valid = false;    // the shadow map slice holds a placement this feature made
		bool reused = false;   // the cascade is not culled or drawn this frame
		float u = 0, v = 0;    // snapped square centre in the light basis
		float halfExtent = 0;  // half side of the drawn square
		float w = 0;           // slice centre along the light's view axis when drawn
		RE::NiPoint3 sunVector;
		uint32_t framesReused = 0;
		float texelSize = 0;  // world units per shadow map texel of the cascade's current contents
		float sign = 1.0f;    // sign of the engine's culling plane distances on the inside
		const RE::BSShaderAccumulator* accumulator = nullptr;
		REX::W32::XMFLOAT4X4 lightTransform{};
	};

	/** @brief Runs after the engine placed every cascade camera for this frame. */
	void OnCamerasUpdated(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
	/** @brief Bounding sphere of the view slice [a_near, a_far] in the light camera's basis. */
	static Fit FitSlice(const RE::NiCamera* viewCamera, const RE::NiCamera* lightCamera, float a_near, float a_far);
	/** @brief Re-places a cascade camera on a texel-snapped square and culls to that square. */
	void PlaceCascade(RE::BSShadowLight::ShadowmapDescriptor& desc, const Fit& fit, float halfExtent, CascadeState& state) const;
	/** @brief Makes the cascade's culling volume empty so its cull visits nothing. */
	static void RejectAllCasters(RE::BSShadowLight::ShadowmapDescriptor& desc, float sign);
	/** @brief Size of the sun shadow map array's slices in texels. */
	uint32_t GetShadowMapSize();

	std::array<CascadeState, kMaxCascades> cascades{};
	const RE::BSShadowDirectionalLight* sunLight = nullptr;
	uint32_t shadowMapSize = 0;
	std::array<uint64_t, kMaxCascades> drawCount{}, reuseCount{};

	struct Hooks
	{
		struct BSShadowDirectionalLight_UpdateCamera
		{
			static bool thunk(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
			static inline REL::Relocation<decltype(thunk)> func;
		};
		static void Install();
	};
};
