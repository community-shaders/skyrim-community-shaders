#ifndef __PHYSICAL_GLARE_DEPENDENCY_HLSL__
#define __PHYSICAL_GLARE_DEPENDENCY_HLSL__

#include "Common/OrgResources.hlsli"

// PhysicalGlare::GlareCB. Each shader lists it as the LATCH entry Glare, then copies its fields into statics of the same names with
// GLARE_CB_FIELDS(ORG_GLOBAL_STATIC).
#define GLARE_CB_FIELDS(M)          \
	M(float, Threshold)             \
	M(float, Intensity)             \
	M(float, ScatterStrength)       \
	M(uint, ApertureMode)           \
	M(int, ApertureBlades)          \
	M(float, ApertureRotation)      \
	M(float, AdaptSpeed)            \
	M(float, DeltaTime)             \
	M(uint, FFTResolution)          \
	M(float, PaddingRatio)          \
	M(float, ScreenWidth)           \
	M(float, ScreenHeight)          \
	M(uint, Padding)                \
	M(float, FresnelExponent)       \
	M(float, ChromaticSpread)       \
	M(float, ApertureSize)          \
	M(float, PSFSharpness)          \
	M(float, PSFNoiseFloor)         \
	M(uint, EnableEyelashes)        \
	M(float, EyelashCurvature)      \
	M(uint, EyelashCount)           \
	M(float, EyelashLength)         \
	M(uint, ParticleCount)          \
	M(float, ParticleSize)          \
	M(uint, GratingCount)           \
	M(float, GratingStrength)       \
	M(float, TearFilmStrength)      \
	M(float, TearFilmSpeed)         \
	M(uint, TearFilmComplexity)     \
	M(float, TearFilmTime)          \
	M(uint, SutureBranches)         \
	M(float, SutureStrength)        \
	M(float, SutureWidth)           \
	M(uint, StarburstCount)         \
	M(float, StarburstStrength)     \
	M(float, StarburstIrregularity) \
	M(uint, DustCount)              \
	M(float, DustSize)              \
	M(uint, BladeRoughnessFreq)     \
	M(float, BladeRoughnessAmp)     \
	M(uint, ScratchCount)           \
	M(float, ScratchOpacity)        \
	M(float, ScratchLength)         \
	M(float, ScratchWidth)          \
	M(float, SphericalAberration)   \
	M(uint, UseAP1)                 \
	M(float, KernelScale)           \
	M(float, _pad11)

struct GlareConstants
{
	GLARE_CB_FIELDS(ORG_GLOBAL_MEMBER)
};

#define ORG_GLOBAL_LATCH Glare

#endif  // __PHYSICAL_GLARE_DEPENDENCY_HLSL__
