#ifndef __LOD_LANDSCAPE_DEPENDENCY_HLSL__
#define __LOD_LANDSCAPE_DEPENDENCY_HLSL__

// The depth and the colour vertex modules must give a vertex the same position, to the bit, so it is precise. In SPIR-V a caller's `precise`
// does not reach into these functions.

namespace LodLandscape
{
	float4 AdjustLodLandscapeVertexPositionMS(float4 positionMS, row_major float4x4 world, float4 cellParams)
	{
		precise float4 positionWS = mul(world, positionMS);
		precise float4 lowered = positionMS;
		float worldXShift = positionWS.x - cellParams.x;
		float worldYShift = positionWS.y - cellParams.y;
		if ((abs(worldXShift) < cellParams.z) && (abs(worldYShift) < cellParams.w)) {
			lowered.z -= (230 + positionWS.z / 1e9);
		}
		return lowered;
	}

	float4 AdjustLodLandscapeVertexPositionCS(float4 positionCS)
	{
		precise float depthOffset = min(1, 1e-4 * max(0, positionCS.z - 70000)) * 0.5;
		precise float depth = positionCS.z + depthOffset;
		positionCS.z = depth;
		return positionCS;
	}
}

#endif  // __LOD_LANDSCAPE_DEPENDENCY_HLSL__