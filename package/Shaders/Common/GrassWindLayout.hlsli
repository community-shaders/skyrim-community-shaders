#ifndef GRASS_WIND_LAYOUT_HLSLI
#define GRASS_WIND_LAYOUT_HLSLI

// Grass Collision's wind for GrassWind.hlsli. GrassFrame.h includes this file inside GrassShared, so it is declared once
// (SceneRenderer/SharedLayout.hlsli).

#ifdef __cplusplus
using uint = std::uint32_t;
#else
#	include "SceneRenderer/SharedLayout.hlsli"
#endif

static const uint kGustSamples = 64;

struct WindConstants
{
	// Gust strength setting, 0-2: scales the gust envelope the shader looks up per instance.
	float gust;
	// Strength and rain; the shake is this times the gust at the instance. The phases are in radians.
	float flutter;
	float flutterPhase;
	float flutterPrevPhase;

	// Wind direction (unit) and the gust's delay in seconds per world unit along it. 0: it reaches everything at once.
	SHARED_FLOAT2(frontDir);
	float frontSecondsPerUnit;
	// Scale of the rolling ripple, 0-1 (lowered in storms).
	float rippleScale;

	// The gust envelope at now + (-GrassCollision::kGustTableHalfWindow .. +kGustTableHalfWindow) seconds.
	float gustTable[kGustSamples];

	// Storm waves: weight 0-1 (storminess) and irregularity 0-1. The storm wave time is per bucket.
	float stormWave;
	float stormVariation;
	// Last frame's time in seconds: the shader reads last frame's gust this far back in the table (0 = same as now).
	float gustPrevSeconds;
	float pad1;
};

#endif  // GRASS_WIND_LAYOUT_HLSLI
