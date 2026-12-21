#ifndef __DCLF_PLACEMENT_HLSLI__
#define __DCLF_PLACEMENT_HLSLI__

// An object's placement by its slot (LightingConstants.h, BindlessPlacement): what a move changes.
struct DCLFPlacement
{
	float4 World[3];          // row_major float3x4, absolute: the vertex stage subtracts the drawing camera's eye
	float4 PreviousWorld[3];  // likewise, against the previous eye
	// The culling's (BuildDrawsCS): the world bound (centre, radius; a negative radius hides the object), and the sun entry's sphere.
	float4 Bound;
	float4 SunEntry;
	// The fade node's world bound centre, and in w its LOD type plus 16 (kLodFadeHeld) when its LOD fades do not apply; w < 0
	// without one.
	float4 LodFadeNode;
	// For interleaving with ordered nodes: the nearest BSOrderedNode's world bound centre over a blended leaf, and its ordinal under it (the
	// bits of a uint) in w; 0 under none. Read by the forward sort alone (BuildDrawsCS.hlsl).
	float4 ForwardSort;
};

#endif  // __DCLF_PLACEMENT_HLSLI__
