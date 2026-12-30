#ifndef GRASS_WIND_HLSLI
#define GRASS_WIND_HLSLI

// Grass wind gusts, flutter and storm waves. Owned by Grass Collision; Grass Optimizations calls ApplyGrassWind from its culling shader.

#include "Common/Math.hlsli"
#include "Common/Random.hlsli"

#ifndef GRASS_WIND_REGISTER
#	define GRASS_WIND_REGISTER b2
#endif

// Matches GrassCollision::GrassWindCB.
cbuffer GrassWindParams : register(GRASS_WIND_REGISTER)
{
	// Gust strength 0-2, flutter gain 0-2, shake phase now and last frame (radians).
	float Gust;
	float Flutter;
	float FlutterPhase;
	float FlutterPrevPhase;

	// Gust front: unit wind direction and seconds of delay per world unit (0 = no sweep).
	float3 FrontParams;
	// Scale of the rolling ripple, 0-1 (lowered in storms).
	float RippleScale;

	// Gust envelope at now - 8 s .. now + 8 s, 64 samples (kGustTableSize / kGustTableHalfWindow in GrassCollision.h).
	float4 GustTable[16];

	// Storm waves: weight 0-1 and irregularity 0-1 (the storm wave time is per bucket).
	float StormWave;
	float StormVariation;
	// Last frame's time in seconds: last frame's gust is the table read this far back.
	float GustPrevSeconds;
	float GrassWindPad1;
};

// The vanilla wave with a random length and height: slow sines with unrelated frequencies warp the phase and vary the height along the
// travel direction. Every sine here repeats every 200 pi of the timer, which the CPU wrap relies on (kStormTimerWrap).
float StormWindScalar(float2 localXY, float timer, float variation)
{
	float u = (localXY.x + localXY.y) * -0.0078125 + timer;
	// The warp stretches and squeezes the wave locally (wavelength about 0.6x to 2.4x). Its slope stays under 0.6, so the phase
	// always rises and the wave never folds back on itself.
	u += variation * 1.1 * (sin(0.23 * u + 1.3) + 0.5 * sin(0.61 * u + 4.1));
	const float phase = 0.4 * u;
	float sine, cosine;
	sincos(phase, sine, cosine);
	const float v = (sin(Math::PI * sine) + sin(Math::TAU * sine)) * 0.3 + 0.2 * cos(Math::PI * cosine);
	const float amp = 1.0 + variation * (0.4 * sin(0.37 * u + 0.7) + 0.3 * sin(0.83 * u + 2.9));
	return v * amp;
}

// Gust envelope at table time t seconds (0 = now - 8 s, 16 = now + 8 s), interpolated and clamped to the table's ends.
float SampleGustTable(float t)
{
	const float tablePos = clamp(t * (63.0 / 16.0), 0.0, 63.0);
	const uint t0 = (uint)tablePos;
	const uint t1 = min(t0 + 1, 63u);
	return lerp(GustTable[t0 >> 2][t0 & 3], GustTable[t1 >> 2][t1 & 3], frac(tablePos));
}

// Takes the vanilla wave (x = now, y = last frame) and blends the storm waves in. localXY is the instance position the wave is based on.
float2 ApplyStormWaves(float2 wind, float2 localXY, float2 stormTimers)
{
	[branch] if (StormWave > 0.001)
	{
		// In storms the waves are faster and irregular, blended in with storminess.
		const float2 stormWind = float2(StormWindScalar(localXY, stormTimers.x, StormVariation), StormWindScalar(localXY, stormTimers.y, StormVariation));
		wind = lerp(wind, stormWind, StormWave);
	}
	return wind;
}

// Adds the gusts and flutter to a wave. worldXY is the instance's world position; viewXY is its position relative to the camera.
float2 ApplyGrassGusts(float2 wind, float2 worldXY, float2 viewXY)
{
	[branch] if (Gust > 0.001)
	{
		// Gust at this instance: the gust table shifted by how far downwind of the camera it is, so a gust sweeps across the land.
		// x = now, y = last frame (read GustPrevSeconds earlier), matching the two wind components for the motion vectors.
		const float delay = dot(viewXY, FrontParams.xy) * FrontParams.z;
		const float2 gustHere = float2(SampleGustTable(8.0 - delay), SampleGustTable(8.0 - delay - GustPrevSeconds)) * Gust;

		// A gust leans the grass along the wind and flattens the ripple while it lasts; it eases back when the gust passes.
		const float2 gustKeep = 1.0 - 0.5 * saturate(gustHere);
		wind = wind * (RippleScale * gustKeep) + gustHere * 0.9;

		// Flutter: fast shaking along the wind during the gust only. Each instance has its own phase from its position.
		const float2 flutterHere = saturate(gustHere) * Flutter;
		[branch] if (max(flutterHere.x, flutterHere.y) > 0.001)
		{
			const float instancePhase = (Random::pcg3d(asuint(int3(worldXY, 0))).x >> 8) * (Math::TAU / 16777216.0);
			const float2 phase = float2(FlutterPhase, FlutterPrevPhase) + instancePhase;
			wind += flutterHere * 0.35 * (0.6 * sin(phase) + 0.4 * sin(3.0 * phase + instancePhase));
		}
	}
	else
	{
		wind *= RippleScale;
	}

	// Vanilla grass wind is about +/-0.8. The default storm gust reaches about 1.5; this only catches every slider at its maximum together.
	wind = clamp(wind, -2.0, 2.0);

	return wind;
}

// Takes the vanilla wave and returns it with all of the grass wind applied.
float2 ApplyGrassWind(float2 wind, float2 localXY, float2 worldXY, float2 viewXY, float2 stormTimers)
{
	return ApplyGrassGusts(ApplyStormWaves(wind, localXY, stormTimers), worldXY, viewXY);
}

#endif
