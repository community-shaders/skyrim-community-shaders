#ifndef __DCLF_PLACEMENT_HLSLI__
#define __DCLF_PLACEMENT_HLSLI__

static const uint kLodFadeHeld = 16u;      // Mirrors kLodFadeHeld
static const uint kLodFadeDecal = 32u;     // Mirrors kLodFadeDecal
static const uint kLodFadeNodeless = 64u;  // Mirrors kLodFadeNodeless

// LightingConstants.h, BindlessPlacement: what a move changes.
struct DCLFPlacement
{
	float4 World[3];          // row_major float3x4, absolute: the vertex stage subtracts the drawing camera's eye
	float4 PreviousWorld[3];  // likewise, against the previous eye
	// For the culling: the world bound (centre, radius; a negative radius hides the object), and the sun entry's sphere.
	float4 Bound;
	float4 SunEntry;
	// The fade node's world bound centre, and in w its LOD type plus the bits above (LodFade.h); w < 0 without one, or 96 for a decal without
	// one that fades by distance.
	float4 LodFadeNode;
	// For the forward sort: the nearest BSOrderedNode's world bound centre over a blended leaf, and in w its ordinal under it (the bits of a
	// uint), 0 under none.
	float4 ForwardSort;
};

#endif  // __DCLF_PLACEMENT_HLSLI__
