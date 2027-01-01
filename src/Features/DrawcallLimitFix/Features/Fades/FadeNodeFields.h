#pragma once

// The fields of a BSFadeNode that DCLF reads and writes, the same on SE and AE. The fade bits are in Engine::kObjectFlags.

#include <cstddef>

namespace DCLF::Features::Fades::FadeNodeField
{
	inline constexpr std::size_t kFadeAmount = 0x100;      // float, NiAVObject::fadeAmount
	inline constexpr std::size_t kNearDistance = 0x128;    // float
	inline constexpr std::size_t kFarDistance = 0x12C;     // float
	inline constexpr std::size_t kCurrentFade = 0x130;     // float
	inline constexpr std::size_t kSnapRadius = 0x134;      // float
	inline constexpr std::size_t kLastVisible = 0x13C;     // int32, the frame
	inline constexpr std::size_t kAmountFade = 0x140;      // float, the fade amount's last step
	inline constexpr std::size_t kLodMetric = 0x144;       // float
	inline constexpr std::size_t kPreviousMetric = 0x148;  // float
	inline constexpr std::size_t kBlend = 0x14C;           // float, the LOD cross-fade
	inline constexpr std::size_t kLodLevel = 0x152;        // byte
	inline constexpr std::size_t kLodType = 0x153;         // byte: the LOD type in the low nibble, the transition above it
}
