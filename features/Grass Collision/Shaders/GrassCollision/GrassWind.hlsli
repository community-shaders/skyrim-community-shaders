#ifndef GRASS_WIND_HLSLI
#define GRASS_WIND_HLSLI

// Grass wind gusts, flutter and storm waves. Owned by Grass Collision; Grass Optimizations calls ApplyGrassWind from its culling shader.

#include "Common/Math.hlsli"
#include "Common/Random.hlsli"

// Matches GrassCollision::GrassWindCB.
cbuffer GrassWindParams : register(b2)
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

	float2 GrassWindPad0;
	// Last frame's time in seconds: last frame's gust is the table read this far back.
	float GustPrevSeconds;
	float GrassWindPad1;
};

// Gust envelope at table time t seconds (0 = now - 8 s, 16 = now + 8 s), interpolated and clamped to the table's ends.
float SampleGustTable(float t)
{
	const float tablePos = clamp(t * (63.0 / 16.0), 0.0, 63.0);
	const uint t0 = (uint)tablePos;
	const uint t1 = min(t0 + 1, 63u);
	return lerp(GustTable[t0 >> 2][t0 & 3], GustTable[t1 >> 2][t1 & 3], frac(tablePos));
}

// Takes the vanilla wave (x = now, y = last frame) and returns it with the grass wind applied. localXY is the instance position the wave
// is based on; worldXY is its world position;
// viewXY is its position relative to the camera.
float2 ApplyGrassWind(float2 wind, float2 localXY, float2 worldXY, float2 viewXY)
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

#endif
