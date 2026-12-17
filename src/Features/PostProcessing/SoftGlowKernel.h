#pragma once

#include <algorithm>
#include <array>
#include <cmath>

/// Maps the Soft Glow sliders to the values its shaders read. Free of D3D and menu
/// dependencies so the same maths can be run outside the game.
namespace SoftGlowKernel
{
	constexpr int kMips = 8;  // half resolution down to 1/256

	/// Share of the light that is spread at full Strength. Past this the sharp image is lost.
	constexpr float kMaxAmount = 0.6f;
	/// Veil over black at full Strength and Shadow Lift, as a share of the glow there on a square root scale.
	constexpr float kMaxLift = 2.0f;

	/**
	 * @brief Share each blur size has in the glow; the shares sum to one.
	 *
	 * A smooth bump slides from the sharpest mip to the widest one, so Spread can fade
	 * between scenes without a mip popping in.
	 */
	inline std::array<float, kMips> MipWeights(float spread, int mipCount)
	{
		constexpr float kReach = 3.5f;
		const int count = std::clamp(mipCount, 1, kMips);
		const float center = std::clamp(spread, 0.0f, 1.0f) * static_cast<float>(count - 1);
		std::array<float, kMips> weights{};
		float sum = 0.0f;
		for (int i = 0; i < count; ++i) {
			const float offset = (static_cast<float>(i) - center) / kReach;
			const float falloff = std::max(0.0f, 1.0f - offset * offset);
			weights[i] = falloff * falloff;
			sum += weights[i];
		}
		for (auto& weight : weights)
			weight /= sum;
		return weights;
	}

	/// Linear RGB of the glow: -1 cool, 0 neutral, 1 warm. The shader keeps its luminance.
	inline std::array<float, 3> TintColor(float tint)
	{
		constexpr std::array<float, 3> kCool = { 0.70f, 0.95f, 1.50f };
		constexpr std::array<float, 3> kWarm = { 1.35f, 0.95f, 0.50f };
		const float amount = std::clamp(std::abs(tint), 0.0f, 1.0f);
		const auto& target = tint < 0.0f ? kCool : kWarm;
		std::array<float, 3> color{};
		for (size_t i = 0; i < color.size(); ++i)
			color[i] = 1.0f + (target[i] - 1.0f) * amount;
		return color;
	}

	inline float Amount(float strength) { return std::clamp(strength, 0.0f, 1.0f) * kMaxAmount; }
	inline float Lift(float strength, float shadowLift) { return std::clamp(strength, 0.0f, 1.0f) * std::clamp(shadowLift, 0.0f, 1.0f) * kMaxLift; }
}
