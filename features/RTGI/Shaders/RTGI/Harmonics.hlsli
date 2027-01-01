#ifndef __RTGI_HARMONICS_HLSLI__
#define __RTGI_HARMONICS_HLSLI__

#include "Common/Math.hlsli"
#include "RTGI/Common.hlsli"

// The light of a rough surface's specular lobe as a product of two exponentials of spherical harmonics [Silvennoinen et al. 2025,
// "Spherical Harmonic Exponentials for Efficient Glossy Reflections"]. The first has the direction of the reflection, the second the
// middle between that and the normal, which tells how the lobe leans and stretches with the view. A probe has 33 coefficients per
// channel: those up to the fourth band of the first and up to the second band of the second, which share the constant one. They cover
// all roughnesses from HARMONIC_ROUGHNESS on, as the bands fade like those of a von Mises-Fisher distribution with a
// concentration of 1 / alpha, where alpha is the square of the roughness. FitRadianceCS finds them. The channels are the light, and the
// visibility of the sky
namespace RTGI
{
	static const uint LONG_BANDS = 4, SHORT_BANDS = 2;  // Along the reflection, and along the middle
	static const uint HARMONICS = (LONG_BANDS + 1) * (LONG_BANDS + 1) + (SHORT_BANDS + 1) * (SHORT_BANDS + 1) - 1;
	static const uint HARMONIC_GROUPS = HARMONICS / 8;           // Coefficients that share four words, one per channel. The last one is alone
	static const uint HARMONIC_WORDS = 4 * HARMONIC_GROUPS + 1;  // Per probe. Mirrors RTGI.h
	static const uint HARMONICS_FITTED = 0x10000;                // Set in the last word once there are any
	static const float HARMONIC_ROUGHNESS = 0.5;                 // Smoother surfaces look as rough as this. Mirrors RTGI.cpp

	// How much a band is left of at a roughness. Mirrors RTGI.cpp
	float BandFade(uint band, float alpha)
	{
		return exp(-0.5 * float(band * (band + 1)) * alpha);
	}

	// The functions that belong to the coefficients, written out as loops take minutes to compile. Equal to HarmonicTerms in RTGI.cpp
	void HarmonicTerms(float3 r, float3 normal, float roughness, out float terms[HARMONICS])
	{
		float fades[LONG_BANDS];
		[unroll] for (uint i = 0; i < LONG_BANDS; i++)
			fades[i] = BandFade(i + 1, roughness * roughness);
		float3 h = normalize(normal + r);
		float rr = r.z * r.z, hh = h.z * h.z;
		// Powers of x + iy
		float2 r1 = r.xy, h1 = h.xy;
		float2 r2 = float2(r1.x * r1.x - r1.y * r1.y, 2.0 * r1.x * r1.y), h2 = float2(h1.x * h1.x - h1.y * h1.y, 2.0 * h1.x * h1.y);
		float2 r3 = float2(r2.x * r1.x - r2.y * r1.y, r2.x * r1.y + r2.y * r1.x);
		float2 r4 = float2(r2.x * r2.x - r2.y * r2.y, 2.0 * r2.x * r2.y);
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
		terms[25] = fades[0] * 0.488603 * h1.y;
		terms[26] = fades[0] * 0.488603 * h.z;
		terms[27] = fades[0] * 0.488603 * h1.x;
		terms[28] = fades[1] * 0.546274 * h2.y;
		terms[29] = fades[1] * 1.092548 * h.z * h1.y;
		terms[30] = fades[1] * (0.946175 * hh - 0.315392);
		terms[31] = fades[1] * 1.092548 * h.z * h1.x;
		terms[32] = fades[1] * 0.546274 * h2.x;
	}
}

#endif  // __RTGI_HARMONICS_HLSLI__
