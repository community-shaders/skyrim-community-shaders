#pragma once

#include "EngineFix.h"

#include <array>

/**
 * @brief Makes the sun's shadow cascades cheaper and steadier while keeping the engine's own shadow maps.
 *
 * Every cascade is fitted to a texel-snapped bounding sphere of its view slice, so its texel size
 * and grid stay fixed while the camera turns and shadows stop shimmering. The middle and far cascades
 * are drawn with a margin and reused for a few frames while the margin still covers the slice and
 * the sun has turned less than about a texel. A reused cascade is neither culled nor drawn and keeps
 * the light transform it was drawn with, so the shadow mask and every `t98` consumer stay consistent
 * with its depth.
 */
struct ShadowCascadeCacheFix : EngineFix
{
	/** @brief Returns the human-readable name of this fix. */
	std::string GetName() override { return "Shadow Cascade Cache Fix"; }

	/** @brief Hooks BSShadowDirectionalLight::UpdateCamera to place and reuse the sun cascades. */
	void Install() override;

	/** @brief Cascades the engine draws for the sun at most (`iNumSplits`). */
	static constexpr uint32_t kMaxCascades = 3;
	/** @brief Frames each cascade may be reused before it is redrawn, nearest first; 0 draws it every frame. A timed redraw may wait one more frame so cascades redraw on different frames. */
	static constexpr std::array<uint32_t, kMaxCascades> kMaxReuseFrames = { 0, 8, 16 };
	/** @brief Extra half extent drawn around a reused cascade, as a fraction of its sphere radius. */
	static constexpr float kReuseMargin = 0.15f;

	/**
	 * @brief Called before the engine draws one sun cascade; skips it when it is reused this frame.
	 * @param light The shadow light drawing the cascade.
	 * @param desc The cascade's descriptor.
	 * @param renderedCount The engine's shadow map counter, advanced as a drawn cascade would.
	 * @return True when the cascade was skipped and must not be drawn.
	 */
	static bool TrySkipCascade(const RE::BSShadowDirectionalLight* light, RE::BSShadowLight::ShadowmapDescriptor& desc, uint32_t& renderedCount);

	/**
	 * @brief Called after the engine drew one sun cascade; keeps its light transform for reuse.
	 * @param light The shadow light that drew the cascade.
	 * @param desc The cascade's descriptor.
	 */
	static void CascadeDrawn(const RE::BSShadowDirectionalLight* light, const RE::BSShadowLight::ShadowmapDescriptor& desc);

	/**
	 * @brief Reports whether terrain is left out of the cascade an accumulator fills.
	 * @param accumulator The shadow map accumulator collecting casters.
	 * @return True for the farthest sun cascade while Terrain Shadows covers the worldspace.
	 */
	static bool SkipsTerrain(const RE::BSShaderAccumulator* accumulator);

	/** @brief Whether the sun cascade at this descriptor index keeps its earlier shadow map this frame. */
	static bool IsReused(size_t index) { return index < kMaxCascades && cascades[index].reused; }

	/** @brief Whether this accumulator fills a sun cascade that keeps its earlier shadow map this frame. */
	static bool IsReused(const RE::BSShaderAccumulator* accumulator)
	{
		return accumulator && std::ranges::any_of(cascades, [&](const CascadeState& state) { return state.reused && state.accumulator == accumulator; });
	}

	/** @brief Times the sun cascade at this descriptor index was drawn; unchanged while its shadow map is kept. */
	static uint32_t DrawCount(size_t index) { return index < kMaxCascades ? cascades[index].drawCount : 0; }

	/** @brief Drops every cached cascade so the next frame draws them all again. */
	static void Invalidate()
	{
		for (auto& state : cascades)
			state.valid = false;
	}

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
		bool valid = false;    // the shadow map slice holds a placement this fix made
		bool reused = false;   // the cascade is not culled or drawn this frame
		float u = 0, v = 0;    // snapped square centre in the light basis
		float halfExtent = 0;  // half side of the drawn square
		float w = 0;           // slice centre along the light's view axis when drawn
		RE::NiPoint3 sunVector;
		uint32_t framesReused = 0;
		uint32_t drawCount = 0;
		float texelSize = 0;  // world units per shadow map texel of the cascade's current contents
		float sign = 1.0f;    // sign of the engine's culling plane distances on the inside
		REX::W32::XMFLOAT4X4 lightTransform{};
		const RE::BSShaderAccumulator* accumulator = nullptr;
	};

	/** @brief Runs after the engine placed every cascade camera for this frame. */
	static void OnCamerasUpdated(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
	/** @brief Bounding sphere of the view slice [a_near, a_far] in the light camera's basis. */
	static Fit FitSlice(const RE::NiCamera* viewCamera, const RE::NiCamera* lightCamera, float a_near, float a_far);
	/** @brief Re-places a cascade camera on a texel-snapped square and culls to that square. */
	static void PlaceCascade(RE::BSShadowLight::ShadowmapDescriptor& desc, const Fit& fit, float halfExtent, CascadeState& state);
	/** @brief Makes the cascade's culling volume empty so its cull visits next to nothing. */
	static void RejectAllCasters(RE::BSShadowLight::ShadowmapDescriptor& desc, float sign);
	/** @brief Size of the sun shadow map array's slices in texels. */
	static uint32_t GetShadowMapSize();

	static inline std::array<CascadeState, kMaxCascades> cascades{};
	static inline const RE::BSShadowDirectionalLight* sunLight = nullptr;
	static inline uint32_t shadowMapSize = 0;
	static inline uint32_t cascadeCount = 0;

	struct BSShadowDirectionalLight_UpdateCamera
	{
		static bool thunk(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
