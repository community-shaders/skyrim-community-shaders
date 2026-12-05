#pragma once

namespace Util::ShaderCompileFlags
{
	/**
	 * @brief Whether a shader compiles without FXC optimization.
	 *
	 * FXC /O3 hurts Lighting pixel shaders on both axes (PR #3196): about 3-4x the fxc compile time,
	 * and 6-13% more Lighting GPU time, likely because it flattens branches the driver would keep.
	 * Effect pixel shaders show the same blowup with Physical Sky: /O3 takes about 3.2-3.8x as long.
	 * Debug, partial precision and avoid-flow-control builds keep their own flag policy.
	 *
	 * @param a_lightingPixel Shader is a Lighting pixel shader.
	 * @param a_effectPixel Shader is an Effect pixel shader.
	 * @param a_debugCompile Developer Mode or RenderDoc compile.
	 * @param a_partialPrecision Partial precision is enabled.
	 * @param a_avoidFlowControl Avoid flow control is enabled.
	 */
	[[nodiscard]] constexpr bool SkipsOptimization(bool a_lightingPixel, bool a_effectPixel, bool a_debugCompile, bool a_partialPrecision, bool a_avoidFlowControl)
	{
		return (a_lightingPixel || a_effectPixel) && !a_debugCompile && !a_partialPrecision && !a_avoidFlowControl;
	}
}
