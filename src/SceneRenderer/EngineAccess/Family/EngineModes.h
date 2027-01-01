#pragma once

#include <cstdint>

/**
 * The engine's state modes: the indices into its state tables, which Pipeline::EngineDepthStencilState, EngineRasterState and
 * EngineBlendState take. Only those the draw families set by hand.
 */
namespace SceneRenderer::Family::Mode
{
	inline constexpr std::uint32_t kDepthOff = 0, kDepthTest = 1, kDepthTestWrite = 3;
	inline constexpr std::uint32_t kCullNone = 0, kCullBack = 1;
	inline constexpr std::uint32_t kBlendOff = 0, kBlendAlpha = 1, kBlendAdditive = 2;

	inline constexpr std::uint32_t kWriteNothing = 0;
	inline constexpr std::uint32_t kWriteOpaque = 1;     // what the engine leaves set for opaque draws
	inline constexpr std::uint32_t kWriteWaterMask = 9;  // the water mask's blue in the first target, and the second target
	inline constexpr std::uint32_t kWriteBlended = 11;   // what the engine sets for the blended draws after the opaque ones
}
