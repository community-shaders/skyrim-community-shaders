#include "PostProcessing/ColorGrading/Apply.hlsli"
#include "PostProcessing/fullscreen.hlsli"

Texture2D<float4> TexColor : register(t0);
Texture3D<float4> TexDisplayLut0 : register(t2);
Texture3D<float4> TexDisplayLut1 : register(t3);
Texture3D<float4> TexDisplayLut2 : register(t4);
Texture3D<float4> TexDisplayLut3 : register(t5);
Texture3D<float4> TexFinishingLut0 : register(t6);
Texture3D<float4> TexFinishingLut1 : register(t7);
Texture3D<float4> TexFinishingLut2 : register(t8);
Texture3D<float4> TexFinishingLut3 : register(t9);

#include "PostProcessing/ColorGrading/Include/GT7ToneMapping.hlsli"
#include "PostProcessing/ColorGrading/Include/OpenDRT.hlsli"
#include "PostProcessing/ColorGrading/Include/RenoDXToneMapping.hlsli"
namespace LogType
{
	static const uint ACEScct = (1 << 0);
	static const uint ARRIlogC4 = (1 << 1);
	static const uint SonySLog3 = (1 << 2);
	static const uint Invert = (1 << 3);
};

// https://www.shadertoy.com/view/ss23DD
float3 LiftGammaGain(float3 rgb, float4 lift, float4 gamma, float4 gain)
{
	// This operation only runs on SDR output, irrespective of the scene gamut.
	const float3 lumaWeights = sRGB_2_XYZ_MAT[1];
	float4 liftt = 1.0 - pow(max(1.0 - lift, 0.0), log2(gain + 1.0));

	float4 gammat = gamma.rgba - float4(0.0, 0.0, 0.0, dot(gamma.rgb, lumaWeights));
	float4 gammatTemp = 1.0 + 4.0 * abs(gammat);
	gammat = lerp(gammatTemp, 1.0 / gammatTemp, step(0.0, gammat));

	float3 col = rgb;
	float luma = dot(col, lumaWeights);

	col = pow(max(col, 0.0), gammat.rgb);
	col *= pow(abs(gain.rgb), gammat.rgb);
	col = max(lerp(2.0 * liftt.rgb, 1.0, col), 0.0);

	luma = pow(abs(luma), gammat.a);
	luma *= pow(abs(gain.a), gammat.a);
	luma = max(lerp(2.0 * liftt.a, 1.0, luma), 0.0);

	col += luma - dot(col, lumaWeights);

	return col;
}

bool OklchControlsActive()
{
	bool active = any(oklchSaturation.xyz != float3(1.0, 1.0, 0.0));
	[unroll] for (uint hue = 0; hue < 7; ++hue)
		active = active || any(oklchColorMixer[hue].xyz != float3(0.0, 1.0, 0.0));
	return active;
}

// Combined Oklch adjustments: global saturation/vibrance/hue + per-hue colour mixer
// Single Oklab round-trip for efficiency
float3 ApplyOklchControls(float3 oklab)
{
	float l = oklab.x;
	float c = length(oklab.yz);
	float h = c > 0.0 ? atan2(oklab.z, oklab.y) : 0.0;

	// === Global adjustments ===

	// Saturation
	c *= oklchSaturation.x;

	// Vibrance: perceptual boost for low-saturation colors, preserves already-saturated ones
	float vibranceFactor = 1.0 + (oklchSaturation.y - 1.0) * (1.0 - smoothstep(0.0, 0.5, c));
	c *= max(0, vibranceFactor);

	// Global hue shift
	h += oklchSaturation.z * Math::PI;

	// === Per-hue colour mixer (mimicking Lightroom) ===

	static const float redHue = 0.08120523664;  // 0xff0000

	float lerpFactor = frac(h / (2 * Math::PI) - redHue) * 7;
	uint leftHue = (uint)floor(lerpFactor);
	lerpFactor = lerpFactor - leftHue;
	uint rightHue = (leftHue + 1) % 7;
	float effect = saturate(c / 0.37);

	// Per-hue hue shift
	h += lerp(oklchColorMixer[leftHue].x, oklchColorMixer[rightHue].x, lerpFactor) * Math::PI / 4;

	// Per-hue vibrance
	float hueVibrance = lerp(oklchColorMixer[leftHue].y, oklchColorMixer[rightHue].y, lerpFactor);
	float hueVibranceFactor = 1.0 + (hueVibrance - 1.0) * (1.0 - smoothstep(0.0, 0.5, c));
	c *= max(0, hueVibranceFactor);

	// Per-hue brightness
	l += lerp(oklchColorMixer[leftHue].z, oklchColorMixer[rightHue].z, lerpFactor) * effect;

	// === Reconstruct ===

	oklab.x = l;
	sincos(h, oklab.z, oklab.y);
	oklab.yz *= c;

	return oklab;
}

float3 OklchAdjustments(float3 val, bool controlsActive)
{
	// RgbToOklab/OklabToRgb use linear Rec.709, not the selected working gamut.
	const float3x3 toXYZ = float3x3(workingToXYZ[0].xyz, workingToXYZ[1].xyz, workingToXYZ[2].xyz);
	const float3x3 fromXYZ = float3x3(xyzToWorking[0].xyz, xyzToWorking[1].xyz, xyzToWorking[2].xyz);
	float3 oklab = RgbToOklab(mul(XYZ_2_sRGB_MAT, mul(toXYZ, val)));
	[branch] if (controlsActive)
		oklab = ApplyOklchControls(oklab);
	return mul(fromXYZ, mul(sRGB_2_XYZ_MAT, OklabToRgb(oklab)));
}

float3 ShadowsMidtonesHighlights(float3 color, float3 shadowsGain, float3 midtonesGain, float3 highlightsGain,
	float3 shadowsOff, float3 midtonesOff, float3 highlightsOff,
	float shadowBegin, float shadowEnd, float highlightBegin, float highlightEnd)
{
	float luma = dot(color, workingToXYZ[1].xyz);

	float shadowWeight = 1.0 - smoothstep(shadowBegin, shadowEnd, luma);
	float highlightWeight = smoothstep(highlightBegin, highlightEnd, luma);
	float midtoneWeight = 1.0 - shadowWeight - highlightWeight;

	// Per-zone gain + offset (industry standard: allows both color scaling and color shift)
	float3 gain = shadowsGain * shadowWeight + midtonesGain * midtoneWeight + highlightsGain * highlightWeight;
	float3 offset = shadowsOff * shadowWeight + midtonesOff * midtoneWeight + highlightsOff * highlightWeight;

	return color * gain + offset;
}

float2 IlluminantChromaticity(float temp)
{
	temp *= 1.4388 / 1.438;
	float x = temp <= 7000 ? 0.244063 + (0.09911e3 + (2.9678e6 - 4.6070e9 / temp) / temp) / temp : 0.237040 + (0.24748e3 + (1.9018e6 - 2.0064e9 / temp) / temp) / temp;
	float y = -3 * x * x + 2.87 * x - 0.275;
	return float2(x, y);
}

// Accurate for 1000K < temp < 15000K
// [Krystek 1985, "An algorithm to calculate correlated colour temperature"]
float2 PlanckianLocusChromaticity(float temp)
{
	float u = (0.860117757f + 1.54118254e-4f * temp + 1.28641212e-7f * temp * temp) / (1.0f + 8.42420235e-4f * temp + 7.08145163e-7f * temp * temp);
	float v = (0.317398726f + 4.22806245e-5f * temp + 4.20481691e-8f * temp * temp) / (1.0f - 2.89741816e-5f * temp + 1.61456053e-7f * temp * temp);
	float x = 3 * u / (2 * u - 8 * v + 4);
	float y = 2 * v / (2 * u - 8 * v + 4);
	return float2(x, y);
}

// [McCamy 1992, "Correlated color temperature as an explicit function of chromaticity coordinates"]
float2 PlanckianIsothermal(float temp, float tint)
{
	float u = (0.860117757f + 1.54118254e-4f * temp + 1.28641212e-7f * temp * temp) / (1.0f + 8.42420235e-4f * temp + 7.08145163e-7f * temp * temp);
	float v = (0.317398726f + 4.22806245e-5f * temp + 4.20481691e-8f * temp * temp) / (1.0f - 2.89741816e-5f * temp + 1.61456053e-7f * temp * temp);
	float ud = (-1.13758118e9f - 1.91615621e6f * temp - 1.53177f * temp * temp) / pow(1.41213984e6f + 1189.62f * temp + temp * temp, 2);
	float vd = (1.97471536e9f - 705674.0f * temp - 308.607f * temp * temp) / pow(6.19363586e6f - 179.456f * temp + temp * temp, 2);
	float2 uvd = normalize(float2(u, v));
	u += -uvd.y * tint * 0.05;
	v += uvd.x * tint * 0.05;
	float x = 3 * u / (2 * u - 8 * v + 4);
	float y = 2 * v / (2 * u - 8 * v + 4);
	return float2(x, y);
}

float3x3 GetWhiteBalanceMatrix(out bool useWhiteBalance)
{
	float temp = exposureTemperatureTint.y * 100;
	float tint = exposureTemperatureTint.z;
	float2 srcWhiteDaylight = IlluminantChromaticity(temp);
	float2 srcWhitePlankian = PlanckianLocusChromaticity(temp);

	float2 srcWhite = temp < 4000 ? srcWhitePlankian : srcWhiteDaylight;

	float2 isothermal = PlanckianIsothermal(temp, tint) - srcWhitePlankian;
	srcWhite += isothermal;

	// The XYZ matrices already adapt the working space to D65. Apply only the
	// requested illuminant correction here, avoiding a second native-white shift.
	float2 dstWhite = workingWhitePoint.xy;

	// Skip if source and destination are approximately equal
	useWhiteBalance = !all(abs(srcWhite - dstWhite) < 0.001);
	if (!useWhiteBalance)
		return (float3x3)0;

	float3x3 whiteBalance = ChromaticAdaptation(srcWhite, dstWhite);
	const float3x3 xyzToWorkingMat = float3x3(xyzToWorking[0].xyz, xyzToWorking[1].xyz, xyzToWorking[2].xyz);
	const float3x3 workingToXYZMat = float3x3(workingToXYZ[0].xyz, workingToXYZ[1].xyz, workingToXYZ[2].xyz);
	return mul(xyzToWorkingMat, mul(whiteBalance, workingToXYZMat));
}

float HDRPaperWhiteNits()
{
	return max(hdrPaperWhiteNits, 1.0f);
}

float HDRPeakNits()
{
	return max(hdrPeakNits, HDRPaperWhiteNits());
}

float HDRPeakRatio()
{
	return HDRPeakNits() / HDRPaperWhiteNits();
}

float HDRPeakForReferenceWhite(float referenceWhiteNits)
{
	return HDRPeakRatio() * referenceWhiteNits;
}

/////////////////////////////////////////////////////////////////////////////////

/*
    tizian/tonemapper
        url:    https://github.com/tizian/tonemapper
        license:
            The MIT License (MIT)

            Copyright (c) 2022 Tizian Zeltner

            Permission is hereby granted, free of charge, to any person obtaining a copy
            of this software and associated documentation files (the "Software"), to deal
            in the Software without restriction, including without limitation the rights
            to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
            copies of the Software, and to permit persons to whom the Software is
            furnished to do so, subject to the following conditions:

            The above copyright notice and this permission notice shall be included in all
            copies or substantial portions of the Software.

            THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
            IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
            FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
            AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
            LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
            OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
            SOFTWARE.
*/

float3 Reinhard(float3 val)
{
	val *= tonemapParams[0].x;
	float luma = Color::RGBToLuminance(val);
	float lumaOut = luma / (1 + luma);
	val = val / (luma + 1e-10) * lumaOut;
	val = saturate(val);
	return val;
}

float3 ReinhardExt(float3 val)
{
	val *= tonemapParams[0].x;
	float luma = Color::RGBToLuminance(val);
	float lumaOut = luma * (1 + luma / (tonemapParams[0].y * tonemapParams[0].y)) / (1 + luma);
	val = val / (luma + 1e-10) * lumaOut;
	val = saturate(val);
	return val;
}

float3 HejlBurgessDawsonFilmic(float3 val)
{
	val *= tonemapParams[0].x;
	val = max(0, val - 0.004);
	val = (val * (6.2 * val + .5)) / (val * (6.2 * val + 1.7) + 0.06);
	val = pow(saturate(val), 2.2);
	return val;
}

float3 AldridgeFilmic(float3 val)
{
	val *= tonemapParams[0].x;
	float tmp = 2.0 * tonemapParams[0].y;
	val = val + (tmp - val) * clamp(tmp - val, 0.0, 1.0) * (0.25 / tonemapParams[0].y) - tonemapParams[0].y;
	val = (val * (6.2 * val + 0.5)) / (val * (6.2 * val + 1.7) + 0.06);
	val = pow(saturate(val), 2.2);
	return val;
}

float3 LottesFilmic(float3 val)
{
	val *= tonemapParams[0].x;
	float a = tonemapParams[0].y,
		  d = tonemapParams[0].z;
	float maxHDR = tonemapParams[0].w;
	float midIn = tonemapParams[1].x;
	float midOut = tonemapParams[1].y;

	// In HDR mode, re-derive curve constants so f(maxHDR) = peakOutput
	// while keeping f(midIn) = midOut (SDR midtones unchanged)
	float peakOutput = enableHDR ? HDRPeakRatio() : 1.0;

	float b = (pow(maxHDR, a) * midOut - pow(midIn, a) * peakOutput) /
	          ((pow(maxHDR, a * d) - pow(midIn, a * d)) * midOut * peakOutput),
		  c = (pow(maxHDR, a * d) * pow(midIn, a) * peakOutput - pow(maxHDR, a) * pow(midIn, a * d) * midOut) /
		      ((pow(maxHDR, a * d) - pow(midIn, a * d)) * midOut * peakOutput);

	val = pow(val, a) / (pow(val, a * d) * b + c);
	val = enableHDR ? clamp(val, 0.0, peakOutput) : saturate(val);
	return val;
}

float DayCurve(float x, float k)
{
	const float b = tonemapParams[0].y;
	const float w = tonemapParams[0].z;
	const float c = tonemapParams[0].w;
	const float s = tonemapParams[1].x;
	const float t = tonemapParams[1].y;

	if (x < c) {
		return k * (1.0 - t) * (x - b) / (c - (1.0 - t) * b - t * x);
	} else {
		return (1.0 - k) * (x - c) / (s * x + (1.0 - s) * w - c) + k;
	}
}

float3 DayFilmic(float3 val)
{
	const float b = tonemapParams[0].y;
	const float w = tonemapParams[0].z;
	const float c = tonemapParams[0].w;
	const float s = tonemapParams[1].x;
	const float t = tonemapParams[1].y;

	val *= tonemapParams[0].x;
	float k = (1.0 - t) * (c - b) / ((1.0 - s) * (w - c) + (1.0 - t) * (c - b));
	val = float3(DayCurve(val.r, k), DayCurve(val.g, k), DayCurve(val.b, k));

	val = saturate(val);
	return val;
}

float3 UchimuraFilmic(float3 val)
{
	float P = tonemapParams[0].y;
	const float a = tonemapParams[0].z;
	const float m = tonemapParams[0].w;
	const float l = tonemapParams[1].x;
	const float c = tonemapParams[1].y;
	const float b = tonemapParams[1].z;

	val *= tonemapParams[0].x;

	// In HDR mode, extend the peak brightness proportionally to the display's capability
	if (enableHDR)
		P *= HDRPeakRatio();

	float l0 = ((P - m) * l) / a,
		  S0 = m + l0,
		  S1 = m + a * l0,
		  C2 = (a * P) / (P - S1),
		  CP = -C2 / P;

	float3 w0 = 1.0 - smoothstep(0.0, m, val),
		   w2 = step(m + l0, val),
		   w1 = 1.0 - w0 - w2;

	float3 T = m * pow(val / m, c) + b,           // toe
		L = m + a * (val - m),                    // linear
		S = P - (P - S1) * exp(CP * (val - S0));  // shoulder

	val = T * w0 + L * w1 + S * w2;

	val = enableHDR ? clamp(val, 0.0, P) : saturate(val);
	return val;
}

/*  AgX Reference:
 *  AgX by longbool https://www.shadertoy.com/view/dtSGD1
 *  AgX Minimal by bwrensch https://www.shadertoy.com/view/cd3XWr
 *  Fork AgX Minima troy_s 342 by troy_s https://www.shadertoy.com/view/mdcSDH
 */

// Mean error^2: 3.6705141e-06
float3 AgxDefaultContrastApprox5(float3 x)
{
	float3 x2 = x * x;
	float3 x4 = x2 * x2;

	return +15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x +
	       0.4298 * x2 + 0.1191 * x - 0.00232;
}

// Mean error^2: 1.85907662e-06
float3 AgxDefaultContrastApprox6(float3 x)
{
	float3 x2 = x * x;
	float3 x4 = x2 * x2;

	return -17.86 * x4 * x2 * x + 78.01 * x4 * x2 - 126.7 * x4 * x + 92.06 * x4 -
	       28.72 * x2 * x + 4.361 * x2 - 0.1718 * x + 0.002857;
}

float3 Agx(float3 val)
{
	const float3x3 agx_mat = transpose(
		float3x3(0.842479062253094, 0.0423282422610123, 0.0423756549057051,
			0.0784335999999992, 0.878468636469772, 0.0784336,
			0.0792237451477643, 0.0791661274605434, 0.879142973793104));

	const float min_ev = -12.47393f;
	const float max_ev = 4.026069f;

	// Input transform
	val = mul(agx_mat, val);

	// Log2 space encoding
	val = clamp(log2(val), min_ev, max_ev);
	val = (val - min_ev) / (max_ev - min_ev);

	// Apply sigmoid function approximation
	val = AgxDefaultContrastApprox6(val);

	return val;
}

float3 AgxEotf(float3 val)
{
	const float3x3 agx_mat_inv = transpose(
		float3x3(1.19687900512017, -0.0528968517574562, -0.0529716355144438,
			-0.0980208811401368, 1.15190312990417, -0.0980434501171241,
			-0.0990297440797205, -0.0989611768448433, 1.15107367264116));

	// Undo input transform
	val = mul(agx_mat_inv, val);

	// sRGB IEC 61966-2-1 2.2 Exponent Reference EOTF Display
	// NOTE: We're linearizing the output here. Comment/adjust when
	// *not* using a sRGB render target
	val = pow(saturate(val), 2.2);

	return val;
}

float3 AgxMinimal(float3 val)
{
	val *= tonemapParams[0].x;

	val = Agx(val);
	val = ASC_CDL(val, tonemapParams[0].y, tonemapParams[0].z, tonemapParams[0].w);
	val = Saturation(val, tonemapParams[1].x);
	val = AgxEotf(val);

	return val;
}

// src: https://github.com/ltmx/Melon-Tonemapper
// GPL-3.0 license
float3 MelonHueShift(float3 In)
{
	float A = max(In.x, In.y);
	return float3(A, max(A, In.z), In.z);
}

float3 MelonTonemap(float3 color)
{
	color *= tonemapParams[0].r;

	// remaps the colors to [0-1] range
	// tested to be as close ti ACES contrast levels as possible
	color = pow(color, float3(1.56, 1.56, 1.56));
	color = color / (color + 0.84);

	// governs the transition to white for high color intensities
	float factor = max(color.r, max(color.g, color.b)) * 0.15;  // multiply by 0.15 to get a similar look to ACES
	factor = factor / (factor + 1);                             // remaps the factor to [0-1] range
	factor *= factor;                                           // smooths the transition to white

	// shift the hue for high intensities (for a more pleasing look).
	color = lerp(color, MelonHueShift(color), factor);   // can be removed for more neutral colors
	color = lerp(color, float3(1.0, 1.0, 1.0), factor);  // shift to white for high intensities

	// clamp to [0-1] range
	return clamp(color, float3(0.0, 0.0, 0.0), float3(1.0, 1.0, 1.0));
}

/*
    EmbarkStudios/kajiya
        url:    https://github.com/EmbarkStudios/kajiya
        license:
			Copyright (c) 2019 Embark Studios

			Permission is hereby granted, free of charge, to any
			person obtaining a copy of this software and associated
			documentation files (the "Software"), to deal in the
			Software without restriction, including without
			limitation the rights to use, copy, modify, merge,
			publish, distribute, sublicense, and/or sell copies of
			the Software, and to permit persons to whom the Software
			is furnished to do so, subject to the following
			conditions:

			The above copyright notice and this permission notice
			shall be included in all copies or substantial portions
			of the Software.

			THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF
			ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED
			TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
			PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT
			SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
			CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
			OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR
			IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
			DEALINGS IN THE SOFTWARE.
*/

float KajiyaCurve(float v)
{
	return 1.0 - exp(-v);
}

float3 KajiyaCurve(float3 v)
{
	return 1.0 - exp(-v);
}

float3 KajiyaTonemap(float3 col)
{
	col *= tonemapParams[0].r;

	float3 ycbcr = RgbToYCbCr(col);

	float bt = KajiyaCurve(length(ycbcr.yz) * 2.4);
	float desat = max((bt - 0.7) * 0.8, 0);
	desat = desat * desat;

	float3 desat_col = lerp(col, ycbcr.x, desat);

	float tm_luma = KajiyaCurve(ycbcr.x);
	float3 tm0 = col * max(tm_luma / max(Color::RGBToLuminance(col), 1e-5), 0);
	float final_mult = 0.97;
	float3 tm1 = KajiyaCurve(desat_col);

	return lerp(tm0, tm1, bt * bt) * final_mult;
}

float3 GT7ToneMapping(float3 color)
{
	color *= tonemapParams[0].x;
	// Use HDR Display paper white and peak brightness for seamless HDR output.
	if (enableHDR)
		color = GT7ToneMappingHDR(color, HDRPeakForReferenceWhite(REFERENCE_LUMINANCE));
	else
		color = GT7ToneMappingSDR(color);
	return color;
}

float3 PsychoVTonemap(float3 color)
{
	color *= tonemapParams[0].x;

	// PsychoV expects scene-linear BT.709 input. The surrounding Color Grading
	// pipeline converts into this native space before invoking the tonemapper.
	const float linearGrey = 0.18f;
	return renodx::tonemap::psychov::psychotm_test35(
		color,
		enableHDR ? HDRPeakRatio() : 1.0f,
		1.0f,                 // exposure, applied above
		tonemapParams[0].y,   // highlights
		tonemapParams[0].z,   // shadows
		tonemapParams[0].w,   // contrast
		tonemapParams[1].x,   // purity
		1.0f,                 // bleaching, reserved
		100.0f,               // clip point, reserved
		1.0f,                 // hue restore, reserved
		1.0f,                 // encoded response power, reserved
		0,                    // white curve mode, reserved
		tonemapParams[1].y,   // cone response
		linearGrey,           // adaptation anchor
		linearGrey,           // output background anchor
		tonemapParams[1].z,   // gamut compression strength
		enableHDR ? 1 : 0,    // target gamut: BT.2020 for HDR, BT.709 for SDR
		1.0f,                 // adaptive normalization, reserved
		tonemapParams[1].w);  // compression power, 0 = auto
}

float3 NeutwoTonemap(float3 color)
{
	color *= tonemapParams[0].x;

	float peak = enableHDR ? HDRPeakRatio() : 1.0f;
	float clipPoint = max(tonemapParams[0].y, peak);
	if (enableHDR)
		return ColorGradingRenoDX::NeutwoBT2020(color, peak, clipPoint);
	else
		return renodx::tonemap::neutwo::BT709(color, peak, clipPoint);
}

float3 ACESTonemap(float3 color)
{
	color = max(0.0f, color * tonemapParams[0].x);

	float minNits = max(tonemapParams[0].y, 0.0001f);
	float peakNits = enableHDR ? HDRPeakNits() : REFERENCE_LUMINANCE;
	float diffuseWhiteNits = enableHDR ? HDRPaperWhiteNits() : REFERENCE_LUMINANCE;

	if (enableHDR)
		return ColorGradingRenoDX::ACESBT2020(color, minNits, peakNits, diffuseWhiteNits, ColorGradingRenoDX::ACES_DEFAULT_MID_GRAY_VALUE);
	else
		return ColorGradingRenoDX::ACESSDRBT709(color, minNits);
}

float3 FrostbiteTonemap(float3 color)
{
	color = max(0.0f, color * tonemapParams[0].x);
	if (max(color.r, max(color.g, color.b)) <= 0.0f)
		return 0.0f;

	float maxValue = enableHDR ? HDRPeakRatio() : 1.0f;
	float rolloffStart = min(tonemapParams[0].y, maxValue);
	if (enableHDR)
		return ColorGradingRenoDX::FrostbiteBT2020(color, maxValue, rolloffStart, tonemapParams[0].z, tonemapParams[0].w);
	else
		return renodx::tonemap::frostbite::BT709(color, maxValue, rolloffStart, tonemapParams[0].z, tonemapParams[0].w);
}

float3 HermiteSplineTonemap(float3 color)
{
	color = max(0.0f, color * tonemapParams[0].x);

	float peak = enableHDR ? HDRPeakRatio() : 1.0f;
	float whiteClip = max(tonemapParams[0].y, peak);
	if (enableHDR)
		return ColorGradingRenoDX::HermiteSplineBT2020(color, peak, whiteClip);
	else
		return renodx::tonemap::HermiteSplineLuminanceRolloff(color, peak, whiteClip);
}

////////////////////////////////////////////////////////////////////////

// Linear to Log
float3 ACEScct(float3 linearColor, bool inverse)
{
	const float a = 10.5402377416545;
	const float b = 0.0729055341958355;
	const float cutoff = 0.0078125;
	const float cutoff2 = 0.155251141552511;

	float3 cct = linearColor;

	if (!inverse) {
		cct = float3(
			linearColor.x > cutoff ? (log2(linearColor.x) + 9.72) / 17.52 : linearColor.x * a + b,
			linearColor.y > cutoff ? (log2(linearColor.y) + 9.72) / 17.52 : linearColor.y * a + b,
			linearColor.z > cutoff ? (log2(linearColor.z) + 9.72) / 17.52 : linearColor.z * a + b);
	} else {
		cct = float3(
			linearColor.x >= cutoff2 ? pow(2, linearColor.x * 17.52 - 9.72) : (linearColor.x - b) / a,
			linearColor.y >= cutoff2 ? pow(2, linearColor.y * 17.52 - 9.72) : (linearColor.y - b) / a,
			linearColor.z >= cutoff2 ? pow(2, linearColor.z * 17.52 - 9.72) : (linearColor.z - b) / a);
	}

	return cct;
}

float3 ARRIlogC4(float3 linearColor, bool inverse)
{
	const float a = 2231.8263;
	const float b = 0.9071359;
	const float c = 0.0928641;
	const float s = 0.6816768;
	const float t = -0.0180570;

	float3 logColor = linearColor;

	if (!inverse) {
		logColor = float3(
			(linearColor.x > t ? (log2(linearColor.x * a + 64) - 6) / 14 * b + c : (linearColor.x - t) / s),
			(linearColor.y > t ? (log2(linearColor.y * a + 64) - 6) / 14 * b + c : (linearColor.y - t) / s),
			(linearColor.z > t ? (log2(linearColor.z * a + 64) - 6) / 14 * b + c : (linearColor.z - t) / s));
	} else {
		logColor = float3(
			(linearColor.x >= 0 ? (pow(2, 14 * (linearColor.x - c) / b + 6) - 64) / a : linearColor.x * s + t),
			(linearColor.y >= 0 ? (pow(2, 14 * (linearColor.y - c) / b + 6) - 64) / a : linearColor.y * s + t),
			(linearColor.z >= 0 ? (pow(2, 14 * (linearColor.z - c) / b + 6) - 64) / a : linearColor.z * s + t));
	}

	return logColor;
}

float3 SonySLog3(float3 linearColor, bool inverse)
{
	float3 logColor = linearColor;

	if (!inverse) {
		logColor = float3(
			(linearColor.x >= 0.0112500 ? (420.0 + log10((linearColor.x + 0.01) / 0.19) * 261.5) / 1023.0 : (linearColor.x * (171.2102946929 - 95.0) / 0.0112500 + 95.0) / 1023.0),
			(linearColor.y >= 0.0112500 ? (420.0 + log10((linearColor.y + 0.01) / 0.19) * 261.5) / 1023.0 : (linearColor.y * (171.2102946929 - 95.0) / 0.0112500 + 95.0) / 1023.0),
			(linearColor.z >= 0.0112500 ? (420.0 + log10((linearColor.z + 0.01) / 0.19) * 261.5) / 1023.0 : (linearColor.z * (171.2102946929 - 95.0) / 0.0112500 + 95.0) / 1023.0));
	} else {
		logColor = float3(
			(linearColor.x > 0.1712102946929 / 1023.0 ? pow(10, (linearColor.x * 1023.0 - 420.0) / 261.5) * 0.19 - 0.01 : (linearColor.x * 1023.0 - 95.0) * 0.0112500 / (171.2102946929 - 95.0)),
			(linearColor.y > 0.1712102946929 / 1023.0 ? pow(10, (linearColor.y * 1023.0 - 420.0) / 261.5) * 0.19 - 0.01 : (linearColor.y * 1023.0 - 95.0) * 0.0112500 / (171.2102946929 - 95.0)),
			(linearColor.z > 0.1712102946929 / 1023.0 ? pow(10, (linearColor.z * 1023.0 - 420.0) / 261.5) * 0.19 - 0.01 : (linearColor.z * 1023.0 - 95.0) * 0.0112500 / (171.2102946929 - 95.0)));
	}

	return logColor;
}

float3 LinearToLogSpace(float3 val, uint logType)
{
	float3 logColor = val;
	if (logType & LogType::ACEScct)
		logColor = ACEScct(val, false);
	else if (logType & LogType::ARRIlogC4)
		logColor = ARRIlogC4(val, false);
	else if (logType & LogType::SonySLog3)
		logColor = SonySLog3(val, false);
	return logColor;
}

float3 LogToLinearSpace(float3 val, uint logType)
{
	float3 linearColor = val;
	if (logType & LogType::ACEScct)
		linearColor = ACEScct(val, true);
	else if (logType & LogType::ARRIlogC4)
		linearColor = ARRIlogC4(val, true);
	else if (logType & LogType::SonySLog3)
		linearColor = SonySLog3(val, true);
	return linearColor;
}

////////////////////////////////////////////////////////////////////////

namespace NeutralGrading
{
	static const uint Input = 1u << 0;
	static const uint Output = 1u << 1;
	static const uint CDL = 1u << 2;
	static const uint Contrast = 1u << 3;
	static const uint TintFade = 1u << 4;
}

float3 SampleExternalLut3D(Texture3D<float4> lutTex, float3 uvw, float3 dims)
{
	float3 coord = (saturate(uvw) * (dims - 1.0) + 0.5) / dims;
	return lutTex.SampleLevel(GradingSampler, coord, 0).rgb;
}

float3 SampleDisplayLutSlot(uint index, float3 uvw, float3 dims)
{
	if (index == 0)
		return SampleExternalLut3D(TexDisplayLut0, uvw, dims);
	if (index == 1)
		return SampleExternalLut3D(TexDisplayLut1, uvw, dims);
	if (index == 2)
		return SampleExternalLut3D(TexDisplayLut2, uvw, dims);
	return SampleExternalLut3D(TexDisplayLut3, uvw, dims);
}

float3 SampleFinishingLutSlot(uint index, float3 uvw, float3 dims)
{
	if (index == 0)
		return SampleExternalLut3D(TexFinishingLut0, uvw, dims);
	if (index == 1)
		return SampleExternalLut3D(TexFinishingLut1, uvw, dims);
	if (index == 2)
		return SampleExternalLut3D(TexFinishingLut2, uvw, dims);
	return SampleExternalLut3D(TexFinishingLut3, uvw, dims);
}

float3 ApplyDisplayLutLogMode(float3 color, uint logMode)
{
	if (logMode == 1)
		return ACEScct(color, false);
	if (logMode == 2)
		return ARRIlogC4(color, false);
	if (logMode == 3)
		return SonySLog3(color, false);
	return color;
}

float3 EvaluateDisplayTransformLut(uint index, float3 sceneColor)
{
	DisplayTransformLutSlotCB slot = displayLuts[index];
	const float3x3 inMat = float3x3(slot.inputMatrix[0].xyz, slot.inputMatrix[1].xyz, slot.inputMatrix[2].xyz);
	float3 lutInput = mul(inMat, sceneColor);
	lutInput = ApplyDisplayLutLogMode(lutInput, slot.logMode);
	float3 lutOutput = SampleDisplayLutSlot(index, lutInput, slot.dimsAndWeight.xyz);
	const float3x3 outMat = float3x3(slot.outputMatrix[0].xyz, slot.outputMatrix[1].xyz, slot.outputMatrix[2].xyz);
	return mul(outMat, lutOutput);
}

float3 BuiltinColorGrading(float3 color, float3x3 whiteBalance, bool useWhiteBalance, bool oklchControlsActive, uint neutralControls)
{
	// Stage 1: Scene RGB (sRGB or ACEScg) → Working color space
	if (enableColorSpaceTransform) {
		const float3x3 inputToWorkingMat = float3x3(inputToWorking[0].xyz, inputToWorking[1].xyz, inputToWorking[2].xyz);
		color = mul(inputToWorkingMat, color);
	}

	// HDR color grading (in working space, linear)
	// Exposure/White Balance
	color *= exposureTemperatureTint.x;
	if (useWhiteBalance)
		color = mul(whiteBalance, color);

	// Oklch adjustments (perceptual, HDR-safe: saturation, vibrance, hue shift, per-hue mixer)
	color = OklchAdjustments(color, oklchControlsActive);

	// Log
	if (logType)
		color = LinearToLogSpace(color, logType);  // Preferably ACEScct

	// ASC CDL
	[branch] if (!(neutralControls & NeutralGrading::CDL))
		color = ASC_CDL(color, asccdl[0].xyz, asccdl[1].xyz, asccdl[2].xyz);

	// Shadows Midtones Highlights (gain + offset per zone)
	color = ShadowsMidtonesHighlights(color, shadows.xyz, midtones.xyz, highlights.xyz,
		shadowsOffset.xyz, midtonesOffset.xyz, highlightsOffset.xyz,
		shadowsHighlightsRange.x, shadowsHighlightsRange.y, shadowsHighlightsRange.z, shadowsHighlightsRange.w);

	// Contrast
	[branch] if (!(neutralControls & NeutralGrading::Contrast))
		color = logType ? LogContrast(color, contrast.xyz, pivot.xyz) : LinearContrast(color, contrast.xyz, pivot.xyz);

	if (logType & LogType::Invert) {
		color = LogToLinearSpace(color, logType);
	}

	// Stage 2: Working → Tonemapper native space
	if (enableColorSpaceTransform) {
		const float3x3 workingToTonemapMat = float3x3(workingToTonemap[0].xyz, workingToTonemap[1].xyz, workingToTonemap[2].xyz);
		color = mul(workingToTonemapMat, color);
	}

	// Tonemap (in tonemapper's native space)
	if (enableTonemap) {
		color = TONEMAP_FUNC(color);
	}

	// Stage 3: Tonemapper native → Output space
	if (enableColorSpaceTransform) {
		const float3x3 tonemapToOutputMat = float3x3(tonemapToOutput[0].xyz, tonemapToOutput[1].xyz, tonemapToOutput[2].xyz);
		color = mul(tonemapToOutputMat, color);
	}

	// LDR post-tonemap adjustments (in output space)
	// Skip when HDR is enabled, as LDR color grading is designed for SDR output
	if (!skipLDR && !enableHDR) {
		// Lift Gamma Gain
		color = LiftGammaGain(color, liftgammagain[0].gbar, liftgammagain[1].gbar, liftgammagain[2].gbar);
	}

	return color;
}

float3 ColorGrading(float3 color, float3x3 whiteBalance, bool useWhiteBalance, bool oklchControlsActive, uint neutralControls)
{
	float3 graded = 0.0;

	[branch] if (builtinGradingWeight > 0.0)
		graded += BuiltinColorGrading(color, whiteBalance, useWhiteBalance, oklchControlsActive, neutralControls) * builtinGradingWeight;

	[branch] if (displayLutCount > 0)
	{
		[loop] for (uint i = 0; i < displayLutCount; ++i)
			graded += EvaluateDisplayTransformLut(i, color) * displayLuts[i].dimsAndWeight.w;
	}

	float3 luminanceVectorOutSpace = enableHDR ? float3(0.2627, 0.6780, 0.0593) : float3(0.2126, 0.7152, 0.0722);
	graded = CorrectOutOfRangeColor(graded, luminanceVectorOutSpace);

	[branch] if (finishingLutCount > 0)
	{
		float hdrScale = 1.0;
		float3 finishingInput = graded;
		if (enableHDR) {
			float maxChannel = max(graded.r, max(graded.g, graded.b));
			if (maxChannel > 1.0) {
				hdrScale = maxChannel;
				finishingInput = graded / maxChannel;
			}
		}
		float3 finished = graded * finishingIdentityWeight;
		[loop] for (uint i = 0; i < finishingLutCount; ++i)
			finished += (SampleFinishingLutSlot(i, finishingInput, finishingLuts[i].dimsAndWeight.xyz) * hdrScale) * finishingLuts[i].dimsAndWeight.w;
		graded = CorrectOutOfRangeColor(finished, luminanceVectorOutSpace);
	}

	return graded;
}

struct ColorGradingVSOutput
{
	float4 Position: SV_POSITION;
	nointerpolation float4 WhiteBalance0: TEXCOORD0;
	nointerpolation float3 WhiteBalance1: TEXCOORD1;
	nointerpolation float3 WhiteBalance2: TEXCOORD2;
	nointerpolation uint OklchControlsActive: TEXCOORD3;
	nointerpolation uint NeutralControls: TEXCOORD4;
};

ColorGradingVSOutput VSColorGrading(uint vertexID : SV_VertexID)
{
	bool useWhiteBalance;
	const float3x3 whiteBalance = GetWhiteBalanceMatrix(useWhiteBalance);
	ColorGradingVSOutput output;
	output.Position = FullscreenTriangleVS(vertexID).Position;
	output.WhiteBalance0 = float4(whiteBalance[0], useWhiteBalance);
	output.WhiteBalance1 = whiteBalance[1];
	output.WhiteBalance2 = whiteBalance[2];
	output.OklchControlsActive = OklchControlsActive();
	output.NeutralControls = 0;
	// Input, Output and TintFade also run around the LUT, so the flags apply with or without skipLUT.
	if (inOutGamma.z == 1.0 && all(cinematic.xyz == 1.0))
		output.NeutralControls |= NeutralGrading::Input;
	if (inOutGamma.w == 1.0)
		output.NeutralControls |= NeutralGrading::Output;
	if (all(asccdl[0].xyz == 1.0) && all(asccdl[1].xyz == 1.0) && all(asccdl[2].xyz == 0.0))
		output.NeutralControls |= NeutralGrading::CDL;
	if (!logType && all(contrast.xyz == 1.0) && all(pivot.xyz != 0.0) && all(isfinite(pivot.xyz)))
		output.NeutralControls |= NeutralGrading::Contrast;
	if (tint.w == 0.0 && fade.w == 0.0 && all(isfinite(tint.xyz)) && all(isfinite(fade.xyz)))
		output.NeutralControls |= NeutralGrading::TintFade;
	return output;
}

float4 PSColorGrading(ColorGradingVSOutput input) : SV_Target
{
	uint2 DTid = uint2(input.Position.xy);
	float3 color = TexColor[DTid].xyz;
	[branch] if (!(input.NeutralControls & NeutralGrading::Input))
		color = ApplyGameCinematic(color);
	else color = abs(color);

	if (skipLUT)
		color = ColorGrading(color, float3x3(input.WhiteBalance0.xyz, input.WhiteBalance1, input.WhiteBalance2), input.WhiteBalance0.w != 0.0,
			input.OklchControlsActive != 0, input.NeutralControls);
	else
		color = ApplyLUT(color);

	color = abs(color);
	[branch] if (!(input.NeutralControls & NeutralGrading::Output))
		color = pow(color, inOutGamma.w);
	[branch] if (!(input.NeutralControls & NeutralGrading::TintFade))
		color = ApplyGameTintFade(color);
	return float4(color, 1);
}

RWTexture3D<float4> RWLUT : register(u0);

[numthreads(8, 8, 8)] void CSLUTGen(uint3 DTid : SV_DispatchThreadID) {
	float3 uvw = float3(DTid) / float3((LUT_SIZE - 1).xxx);
	float4 neutralColor = float4(uvw, 1);
	float3 linearColor = LogToLinear(neutralColor.xyz) - LogToLinear(0);
	bool useWhiteBalance;
	const float3x3 whiteBalance = GetWhiteBalanceMatrix(useWhiteBalance);
	linearColor = ColorGrading(linearColor, whiteBalance, useWhiteBalance, OklchControlsActive(), 0);
	RWLUT[DTid] = float4(linearColor, 1);
}
