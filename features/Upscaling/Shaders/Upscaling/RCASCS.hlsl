// FidelityFX Super Resolution - Robust Contrast Adaptive Sharpening (RCAS)
// Based on https://github.com/GPUOpen-Effects/FidelityFX-FSR/blob/master/ffx-fsr/ffx_fsr1.h
//
// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#include "Common/OrgResources.hlsli"

#define FSR_RCAS_LIMIT (0.25 - (1.0 / 16.0))

// Must match EvaluateConstants (Upscaling/UpscalingPasses.cpp).
struct EvaluateConstants
{
	uint normalsSwap;
	float sharpness;
	float2 pad0;
};

#define RCAS_RESOURCES(X)                \
	X(SRV, Texture2D<float4>, Source, 0) \
	X(UAV, RWTexture2D<float4>, Dest, 0) \
	X(LATCH, EvaluateConstants, Evaluate, 0)
ORG_PUSH_BLOCK(RCAS_RESOURCES(ORG_HANDLE))
RCAS_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	uint2 texDim;
	Dest.GetDimensions(texDim.x, texDim.y);
	if (DTid.x >= texDim.x || DTid.y >= texDim.y)
		return;

	// Algorithm uses minimal 3x3 pixel neighborhood.
	//    b
	//  d e f
	//    h
	// A Load outside the texture reads zero, so the neighbours are clamped to its edge.
	const int2 sp = int2(DTid.xy);
	const int2 last = int2(texDim) - 1;
	const float3 b = Source.Load(int3(sp.x, max(sp.y - 1, 0), 0)).rgb;
	const float3 d = Source.Load(int3(max(sp.x - 1, 0), sp.y, 0)).rgb;
	const float3 e = Source.Load(int3(sp, 0)).rgb;
	const float3 f = Source.Load(int3(min(sp.x + 1, last.x), sp.y, 0)).rgb;
	const float3 h = Source.Load(int3(sp.x, min(sp.y + 1, last.y), 0)).rgb;

	// Luma times 2.
	const float3 lumaWeights = float3(0.5, 1.0, 0.5);
	const float bL = dot(b, lumaWeights);
	const float dL = dot(d, lumaWeights);
	const float eL = dot(e, lumaWeights);
	const float fL = dot(f, lumaWeights);
	const float hL = dot(h, lumaWeights);

	// The divisions below have a floor under their divisors: a flat or black neighbourhood would divide zero by zero.
	const float kFloor = 1e-6;

	// Noise detection.
	const float range = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);
	float nz = 0.25 * (bL + dL + fL + hL) - eL;
	nz = saturate(abs(nz) / max(range, kFloor));
	nz = -0.5 * nz + 1.0;

	// Min and max of ring.
	const float3 mn4 = min(min(min(b, d), f), h);
	const float3 mx4 = max(max(max(b, d), f), h);

	// Limiters. The upper one's divisor is zero where the ring's darkest value is exactly one.
	const float3 hitMin = min(mn4, e) / max(4.0 * mx4, kFloor);
	const float3 upper = 4.0 * mn4 - 4.0;
	const float3 hitMax = (1.0 - max(mx4, e)) / lerp(upper, kFloor, step(abs(upper), kFloor));
	const float3 lobeRGB = max(-hitMin, hitMax);
	float lobe = max(-FSR_RCAS_LIMIT, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * Evaluate.sharpness;

	// Apply noise removal.
	lobe *= nz;

	const float3 sharpened = (lobe * (b + d + h + f) + e) / (4.0 * lobe + 1.0);
	Dest[DTid.xy] = float4(sharpened, 1.0);
}
