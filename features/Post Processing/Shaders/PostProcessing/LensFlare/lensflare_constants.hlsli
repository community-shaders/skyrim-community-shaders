#ifndef __LENSFLARE_CONSTANTS_HLSLI__
#define __LENSFLARE_CONSTANTS_HLSLI__

// LensFlare::LensFlareCB, each field copied into a static of the same name. The including shader defines NUM_GHOSTS and lists the
// LATCH entry LensFlareFrame after its own resources. M(type, name) is a value, A(type, name, count) an array.
#define LENS_FLARE_CB_FIELDS(M, A)     \
	M(float, OutputWidth)              \
	M(float, OutputHeight)             \
	M(float, InputWidth)               \
	M(float, InputHeight)              \
	M(float, ThresholdLevel)           \
	M(float, ThresholdRange)           \
	M(float, GhostStrength)            \
	M(float, GhostChromaShift)         \
	M(float, HaloStrength)             \
	M(float, HaloRadius)               \
	M(float, HaloWidth)                \
	M(float, HaloCompression)          \
	M(float, HaloChromaShift)          \
	M(float, Intensity)                \
	M(uint, FFTResolution)             \
	M(int, GLocalMask)                 \
	M(float3, Tint)                    \
	M(float, KernelScale)              \
	M(float, AspectRatio)              \
	M(int, ApertureBlades)             \
	M(float, ApertureRotation)         \
	M(float, PadScale)                 \
	M(uint, ActiveGhostMask)           \
	M(float, ApertureSize)             \
	M(uint, DisableThreshold)          \
	M(float, _pad0)                    \
	A(float4, GhostColors, NUM_GHOSTS) \
	A(float4, GhostScalesPacked, 2)    \
	A(float4, GhostKernelScalesPacked, 2)

ORG_GLOBAL_LATCH_BEGIN(LensFlareConstants, LensFlareConstants, 1)
LENS_FLARE_CB_FIELDS(ORG_GLOBAL_MEMBER, ORG_GLOBAL_ARRAY)
ORG_GLOBAL_LATCH_END(LensFlareConstants, LensFlareFrame, 1)
#define ORG_GLOBAL_LATCH LensFlareFrame
LENS_FLARE_CB_FIELDS(ORG_GLOBAL_STATIC, ORG_GLOBAL_STATIC_ARRAY)
#undef ORG_GLOBAL_LATCH

#endif  // __LENSFLARE_CONSTANTS_HLSLI__
