#pragma once

#include <cstdint>

// Without includes, so FrameSource.cpp and its test build alone.
namespace SceneRenderer
{
	/** @brief Constant buffer registers whose block is the same for every draw of a pass: VS registers ascending, then PS (FrameBlockViews). */
	inline constexpr std::uint32_t kFramePushVS = (1u << 3) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 11) | (1u << 12) | (1u << 13);
	// PS b7 is missing as Advanced Skin's per-geometry block, and PS b11 as the alpha test reference.
	inline constexpr std::uint32_t kFramePushPS = (1u << 3) | (1u << 5) | (1u << 6) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13);
	inline constexpr std::uint32_t kFramePushBinding = 191;
	// Pushed once per call for plain indirect draws.
	inline constexpr std::uint32_t kDrawPushBinding = 190;
}
