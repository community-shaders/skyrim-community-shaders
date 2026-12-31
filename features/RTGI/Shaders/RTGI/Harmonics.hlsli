#ifndef __RTGI_HARMONICS_HLSLI__
#define __RTGI_HARMONICS_HLSLI__

#include "Common/Math.hlsli"
#include "RTGI/Common.hlsli"

// The light of a rough surface's specular lobe as an exponential of spherical harmonics [Silvennoinen et al. 2025, "Spherical
// Harmonic Exponentials for Efficient Glossy Reflections"]. A probe has 57 coefficients: six bands along the reflection and two
// along the middle between it and the normal, which together also describe the lean and stretch of the lobe. One set covers
// all roughnesses from HARMONIC_ROUGHNESS on. The paper has four bands along the reflection and fades all of them like those
// of a Gaussian. That is only right near the smoothest one, so BAND_FADES has what fits GGX lobes in many surroundings best.
// The logarithm is of the light plus a share of its mean, as else small bright lights would spread over everything. The
// distance of what the lobe sees has coefficients for the same functions, without a logarithm
namespace RTGI
{
	static const uint LONG_BANDS = 6, SHORT_BANDS = 2;  // Along the reflection, and along the middle
	static const uint HARMONICS = (LONG_BANDS + 1) * (LONG_BANDS + 1) + (SHORT_BANDS + 1) * (SHORT_BANDS + 1) - 1;
	static const uint LIGHT_WORDS = (HARMONICS + 1) / 2;           // Two coefficients per word, then the offset
	static const uint REACH_WORDS = (HARMONICS + 7) / 8;           // Eight per word, see EncodeReach
	static const uint HARMONIC_WORDS = LIGHT_WORDS + REACH_WORDS;  // Per probe. Mirrors RTGI.h
	static const float HARMONIC_ROUGHNESS = 0.35;                  // Smoother surfaces look as rough as this. Mirrors RTGI.cpp

	// Of each band from 1 on, first those along the reflection: factors of the powers of the roughness from 0 to 3. Mirrors RTGI.cpp
	static const float4 BAND_FADES[LONG_BANDS + SHORT_BANDS] = {
		float4(1.99680, -2.30999, -2.91832, 2.28892),
		float4(1.49812, -1.30371, -2.40574, 2.09107),
		float4(1.23247, -1.07057, -1.65874, 1.52247),
		float4(1.75121, -4.36337, 3.42905, -0.81518),
		float4(1.87874, -5.76388, 5.90273, -2.00774),
		float4(1.89541, -6.52109, 7.55411, -2.93027),
		float4(-2.57256, 12.14641, -5.89103, 0.05766),
		float4(-2.04969, 13.00699, -15.41846, 5.03806)
	};

	uint2 PackHarmonic(float4 coefficient)
	{
		uint4 halves = f32tof16(clamp(coefficient, -65504.0, 65504.0));
		return halves.xy | halves.zw << 16;
	}

	float4 UnpackHarmonic(uint2 packed)
	{
		return f16tof32(uint4(packed, packed >> 16));
	}

	// The functions that belong to the coefficients, written out as loops take minutes to compile. Equal to HarmonicTerms in RTGI.cpp
	void HarmonicTerms(float3 r, float3 normal, float roughness, out float terms[HARMONICS])
	{
		float4 powers = float4(1.0, roughness, roughness * roughness, roughness * roughness * roughness);
		float fades[LONG_BANDS + SHORT_BANDS];
		[unroll] for (uint i = 0; i < LONG_BANDS + SHORT_BANDS; i++)
			fades[i] = dot(BAND_FADES[i], powers);
		float3 h = normalize(normal + r);
		float rr = r.z * r.z, hh = h.z * h.z;
		// Powers of x + iy
		float2 r1 = r.xy, h1 = h.xy;
		float2 r2 = float2(r1.x * r1.x - r1.y * r1.y, 2.0 * r1.x * r1.y), h2 = float2(h1.x * h1.x - h1.y * h1.y, 2.0 * h1.x * h1.y);
		float2 r3 = float2(r2.x * r1.x - r2.y * r1.y, r2.x * r1.y + r2.y * r1.x);
		float2 r4 = float2(r2.x * r2.x - r2.y * r2.y, 2.0 * r2.x * r2.y);
		float2 r5 = float2(r3.x * r2.x - r3.y * r2.y, r3.x * r2.y + r3.y * r2.x);
		float2 r6 = float2(r3.x * r3.x - r3.y * r3.y, 2.0 * r3.x * r3.y);
		terms[0] = 0.282095;
		terms[1] = fades[0] * 0.488603 * r1.y;
		terms[2] = fades[0] * 0.488603 * r.z;
		terms[3] = fades[0] * 0.488603 * r1.x;
		terms[4] = fades[1] * 0.546274 * r2.y;
		terms[5] = fades[1] * 1.092548 * r.z * r1.y;
		terms[6] = fades[1] * (0.946175 * rr - 0.315392);
		terms[7] = fades[1] * 1.092548 * r.z * r1.x;
		terms[8] = fades[1] * 0.546274 * r2.x;
		terms[9] = fades[2] * 0.590044 * r3.y;
		terms[10] = fades[2] * 1.445306 * r.z * r2.y;
		terms[11] = fades[2] * (2.285229 * rr - 0.457046) * r1.y;
		terms[12] = fades[2] * r.z * (1.865882 * rr - 1.119529);
		terms[13] = fades[2] * (2.285229 * rr - 0.457046) * r1.x;
		terms[14] = fades[2] * 1.445306 * r.z * r2.x;
		terms[15] = fades[2] * 0.590044 * r3.x;
		terms[16] = fades[3] * 0.625836 * r4.y;
		terms[17] = fades[3] * 1.770131 * r.z * r3.y;
		terms[18] = fades[3] * (3.311611 * rr - 0.473087) * r2.y;
		terms[19] = fades[3] * r.z * (4.683326 * rr - 2.00714) * r1.y;
		terms[20] = fades[3] * ((3.702494 * rr - 3.173566) * rr + 0.317357);
		terms[21] = fades[3] * r.z * (4.683326 * rr - 2.00714) * r1.x;
		terms[22] = fades[3] * (3.311611 * rr - 0.473087) * r2.x;
		terms[23] = fades[3] * 1.770131 * r.z * r3.x;
		terms[24] = fades[3] * 0.625836 * r4.x;
		terms[25] = fades[4] * 0.656382 * r5.y;
		terms[26] = fades[4] * 2.075662 * r.z * r4.y;
		terms[27] = fades[4] * (4.403145 * rr - 0.489238) * r3.y;
		terms[28] = fades[4] * r.z * (7.190305 * rr - 2.396768) * r2.y;
		terms[29] = fades[4] * ((9.51188 * rr - 6.341253) * rr + 0.452947) * r1.y;
		terms[30] = fades[4] * r.z * ((7.36787 * rr - 8.186523) * rr + 1.754255);
		terms[31] = fades[4] * ((9.51188 * rr - 6.341253) * rr + 0.452947) * r1.x;
		terms[32] = fades[4] * r.z * (7.190305 * rr - 2.396768) * r2.x;
		terms[33] = fades[4] * (4.403145 * rr - 0.489238) * r3.x;
		terms[34] = fades[4] * 2.075662 * r.z * r4.x;
		terms[35] = fades[4] * 0.656382 * r5.x;
		terms[36] = fades[5] * 0.683184 * r6.y;
		terms[37] = fades[5] * 2.366619 * r.z * r5.y;
		terms[38] = fades[5] * (5.550214 * rr - 0.504565) * r4.y;
		terms[39] = fades[5] * r.z * (10.133258 * rr - 2.763616) * r3.y;
		terms[40] = fades[5] * ((15.199887 * rr - 8.290847) * rr + 0.460603) * r2.y;
		terms[41] = fades[5] * r.z * ((19.226505 * rr - 17.478641) * rr + 2.913107) * r1.y;
		terms[42] = fades[5] * (((14.684486 * rr - 20.024299) * rr + 6.674766) * rr - 0.317846);
		terms[43] = fades[5] * r.z * ((19.226505 * rr - 17.478641) * rr + 2.913107) * r1.x;
		terms[44] = fades[5] * ((15.199887 * rr - 8.290847) * rr + 0.460603) * r2.x;
		terms[45] = fades[5] * r.z * (10.133258 * rr - 2.763616) * r3.x;
		terms[46] = fades[5] * (5.550214 * rr - 0.504565) * r4.x;
		terms[47] = fades[5] * 2.366619 * r.z * r5.x;
		terms[48] = fades[5] * 0.683184 * r6.x;
		terms[49] = fades[6] * 0.488603 * h1.y;
		terms[50] = fades[6] * 0.488603 * h.z;
		terms[51] = fades[6] * 0.488603 * h1.x;
		terms[52] = fades[7] * 0.546274 * h2.y;
		terms[53] = fades[7] * 1.092548 * h.z * h1.y;
		terms[54] = fades[7] * (0.946175 * hh - 0.315392);
		terms[55] = fades[7] * 1.092548 * h.z * h1.x;
		terms[56] = fades[7] * 0.546274 * h2.x;
	}
}

#endif  // __RTGI_HARMONICS_HLSLI__
