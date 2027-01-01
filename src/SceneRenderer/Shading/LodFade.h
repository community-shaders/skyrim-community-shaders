#pragma once

// GetRenderPasses' LOD fades. DCLFObjects.hlsli has the shaders' versions, which must stay the same.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace SceneRenderer
{
	/**
	 * @brief The specular and envmap LOD fades' inputs, as BSFadeNode::OnVisible (AE 105506) and GetRenderPasses (AE 105554) have them. DCLF
	 * keeps both features at any distance and fades them to 0, which matches the engine dropping them. Uploaded to PS b13, c6-c13.
	 */
	struct LodFadeFrame
	{
		float eye[3]{};          // main camera world position
		float lodAdjust = 1.0f;  // NiCamera::lodAdjust
		float specularStart = 0.0f, specularEnd = 0.0f, envmapStart = 0.0f, envmapEnd = 0.0f;
		float metricScale = 0.0f;     // metric per scaled distance (AE 252903)
		float defaultScale = 0.0f;    // scale when the LOD type's divisor is not positive (AE 470010)
		float metricOverride = 0.0f;  // metric every node takes when overridden (AE 414551 against AE 186426)
		float overridden = 0.0f;      // 1 when metricOverride applies
		float divisors[16]{};         // per LOD type (+0x153 & 0xF), lodAdjust / divisor (AE 390867)
		// 1 when BSFadeNode::OnVisible updates the metric (AE 390866). Otherwise nodes keep their fades.
		float fadesOn = 0.0f;
		float refractionStart = 0.0f, refractionEnd = 0.0f;
		float pad = 0.0f;
	};
	static_assert(sizeof(LodFadeFrame) == 128);

	/** @brief fDecalLODFadeStart and End, at PS b13 c15. */
	struct DecalFadeFrame
	{
		float start = 0.05f, end = 0.06f;
		float pad[2]{};
	};
	static_assert(sizeof(DecalFadeFrame) == 16);

	/** @brief The fade node row's w: the LOD type, plus these. Below 0 without a fade node. */
	inline constexpr float kLodFadeHeld = 16.0f;      // the LOD fades do not apply
	inline constexpr float kLodFadeDecal = 32.0f;     // the decal fade does
	inline constexpr float kLodFadeNodeless = 64.0f;  // a decal that fades by its own bound

	/** @brief The metric per unit from the eye to a decal's own bound, without a fade node: 1 / 30000 (AE 254670, SE 304439). */
	inline constexpr float kDecalBoundMetric = 1.0f / 30000.0f;

	/** @brief Whether GetRenderPasses fades a property of these flags as a decal: kDecal or kDynamicDecal, without kNoFade and kMultiIndexSnow. */
	inline constexpr bool DecalLodFades(std::uint64_t a_flags)
	{
		constexpr std::uint64_t kDecals = (1ull << 26) | (1ull << 27), kExempt = (1ull << 35) | (1ull << 41);
		return (a_flags & kDecals) && !(a_flags & kExempt);
	}

	/** @brief A fade node's metric (+0x144). */
	inline float LodMetric(const LodFadeFrame& a_frame, const float* a_centre, std::uint32_t a_type)
	{
		if (a_frame.overridden != 0.0f)
			return a_frame.metricOverride;
		const float divisor = a_frame.divisors[a_type & 0xF];
		const float scale = divisor > 0.0f ? a_frame.lodAdjust / divisor : a_frame.defaultScale;
		const float dx = a_centre[0] - a_frame.eye[0], dy = a_centre[1] - a_frame.eye[1], dz = a_centre[2] - a_frame.eye[2];
		return std::sqrt(dx * dx + dy * dy + dz * dz) * scale * a_frame.metricScale;
	}

	/** @brief 1 up to the start, 0 past the end. */
	inline float LodFadeAt(float a_metric, float a_start, float a_end)
	{
		if (a_end < a_metric)
			return 0.0f;
		if (a_metric <= a_start)
			return 1.0f;
		return std::clamp((a_metric - a_end) / (a_start - a_end), 0.0f, 1.0f);
	}

	/** @brief What GetRenderPasses multiplies a decal's alpha by. At 0 it registers no pass. a_node: the fade node row. */
	inline float DecalLodFade(const LodFadeFrame& a_frame, const DecalFadeFrame& a_decals, const float* a_node, const float* a_bound)
	{
		const std::uint32_t word = a_node[3] > 0.0f ? static_cast<std::uint32_t>(a_node[3]) : 0u;
		if (!(word & static_cast<std::uint32_t>(kLodFadeDecal)))
			return 1.0f;
		float metric = 0.0f;
		if (word & static_cast<std::uint32_t>(kLodFadeNodeless)) {
			const float dx = a_bound[0] - a_frame.eye[0], dy = a_bound[1] - a_frame.eye[1], dz = a_bound[2] - a_frame.eye[2];
			metric = std::clamp((std::sqrt(dx * dx + dy * dy + dz * dz) - a_bound[3]) * kDecalBoundMetric, 0.0f, 1.0f);
		} else if (a_frame.fadesOn != 0.0f) {
			metric = LodMetric(a_frame, a_node, word & 0xFu);
		} else {
			return 1.0f;
		}
		return LodFadeAt(metric, a_decals.start, a_decals.end);
	}
}
