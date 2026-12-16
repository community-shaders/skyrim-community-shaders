#ifndef COMMON_EXTENDED_HORIZON_HLSLI
#define COMMON_EXTENDED_HORIZON_HLSLI

#include "Common/SharedData.hlsli"

namespace ExtendedHorizon
{
	// The same shaders serve all worldspaces, including those without a usable LOD water mesh.
	bool Enabled()
	{
		return SharedData::extendedHorizonSettings.farWaterDistance > 0.0;
	}

	// Depth (z/w) that water folded back from beyond the far clip plane lands at: eight
	// depth quanta inside the far plane, exactly representable in both D24 and D32F
	// buffers - behind everything the scene rendered, in front of the depth clear.
	static const float FoldedDepth = 1.0 - 8.0 / 16777216.0;

	// Scene depth at or beyond this counts as "nothing rendered behind the water": the
	// clear value, folded far water (FoldedDepth), or a depth-biased skirt tile.
	static const float EmptyDepthThreshold = 1.0 - 64.0 / 16777216.0;

	// Scene depth above this is the depth clear, so open sky. It sits between FoldedDepth and
	// the clear: far water folded or clamped near the far plane never reads as sky.
	static const float SkyDepthThreshold = 1.0 - 4.0 / 16777216.0;
}

#endif
