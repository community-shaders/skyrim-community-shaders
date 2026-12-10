#ifndef COMMON_HORIZON_FIX_HLSLI
#define COMMON_HORIZON_FIX_HLSLI

/**
 * Scene depth values around the far plane while the HorizonFix plugin draws water past it.
 * Water.hlsl folds that water onto FoldedDepth and the plugin clamps its skirt to the same
 * value, so every pass that reads scene depth afterwards has to tell it apart from the sky.
 */
namespace HorizonFix
{
	// Depth (z/w) that water folded back from beyond the far clip plane lands at: eight
	// depth quanta inside the far plane, exactly representable in both D24 and D32F
	// buffers - behind everything the scene rendered, in front of the depth clear.
	static const float FoldedDepth = 1.0 - 8.0 / 16777216.0;

	// Scene depth at or beyond this counts as "nothing rendered behind the water": the
	// clear value, folded far water (FoldedDepth), or an external plugin's depth-clamped
	// far-water backdrop a few quanta inside that. The margin is a few world units at the
	// far plane, where no real surface can render.
	static const float EmptyDepthThreshold = 1.0 - 64.0 / 16777216.0;

	// Scene depth above this is the depth clear, so open sky. It sits between FoldedDepth and
	// the clear: far water folded or clamped near the far plane never reads as sky.
	static const float SkyDepthThreshold = 1.0 - 4.0 / 16777216.0;
}

#endif
