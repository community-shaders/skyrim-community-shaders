// The engine's FXAA pass (BSImagespaceShaderFXAA), drawn by EnginePorts/ImageSpace.

#if defined(PSHADER)
#	define ORG_SHARED_CONSTANTS
#	include "Common/OrgEngineConstants.hlsli"
#	include "Common/OrgResources.hlsli"
#	define ISFXAA_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, Src0Tex, 0) X(SAMPLER, SamplerState, Src0Sampler, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(ISFXAA_ORG_RESOURCES(ORG_HANDLE))
ISFXAA_ORG_RESOURCES(ORG_RESOURCE)
static float4 Offsets0 = OrgEngineRow(PerGeometryAt, 0);

float GetLuma(float2 a_uv) { return Src0Tex.SampleLevel(Src0Sampler, a_uv, 0.0).y; }

/** @brief One direction of the search along the edge for its end. */
struct EdgeSearch
{
	float2 uv;
	float delta;  // the luma here, less the edge's mean
	bool found;
};

/** @brief Tests the luma at the search's position, and moves on by a_step unless the edge ends there. */
void Search(inout EdgeSearch a_search, float2 a_step, float a_edgeLuma, float a_threshold)
{
	if (!a_search.found)
		a_search.delta = GetLuma(a_search.uv) - a_edgeLuma;
	a_search.found = abs(a_search.delta) >= a_threshold;
	a_search.uv = a_search.found ? a_search.uv : a_search.uv + a_step;
}

float4 main(float4 position : SV_POSITION0, float2 texCoord : TEXCOORD0) : SV_Target0
{
	const float4 center = Src0Tex.SampleLevel(Src0Sampler, texCoord, 0.0);
	const float luma = center.y;
	const float3 gathered = Src0Tex.GatherGreen(Src0Sampler, texCoord).xyz;
	const float s = gathered.x, se = gathered.y, e = gathered.z;
	const float3 gatheredBack = Src0Tex.GatherGreen(Src0Sampler, texCoord, int2(-1, -1)).xzw;
	const float w = gatheredBack.x, n = gatheredBack.y, nw = gatheredBack.z;

	const float largest = max(max(max(luma, s), e), max(w, n));
	const float range = largest - min(min(e, min(luma, s)), min(w, n));
	if (!(range >= max(largest * 0.166, 0.0833)))  // also for NaN
		return center;

	const float ne = Src0Tex.SampleLevel(Src0Sampler, texCoord, 0.0, int2(1, -1)).y;
	const float sw = Src0Tex.SampleLevel(Src0Sampler, texCoord, 0.0, int2(-1, 1)).y;
	// Each sum is made once and in vanilla's order: which way a tie falls depends on the rounding.
	const float sides = (e + w) + (s + n);
	const float eastCorners = se + ne;
	const float westCorners = nw + sw;
	const float horizontal = abs(luma * -2.0 + (s + n)) * 2.0 + abs(e * -2.0 + eastCorners) + abs(w * -2.0 + westCorners);
	const float vertical = abs(luma * -2.0 + (e + w)) * 2.0 + abs(n * -2.0 + (ne + nw)) + abs(s * -2.0 + (se + sw));
	const bool isHorizontal = horizontal >= vertical;
	const float mean = (sides * 2.0 + (eastCorners + westCorners)) * 0.083333336;

	// The edge runs between this pixel and the neighbour across it that differs more.
	const float before = isHorizontal ? n : w;
	const float after = isHorizontal ? s : e;
	const bool isBefore = abs(before - luma) >= abs(after - luma);
	const float gradient = max(abs(after - luma), abs(before - luma));
	const float edgeLuma = (isBefore ? luma + before : luma + after) * 0.5;
	const float acrossTexel = isHorizontal ? Offsets0.y : Offsets0.x;
	const float across = isBefore ? -acrossTexel : acrossTexel;
	const float2 alongTexel = float2(isHorizontal ? Offsets0.x : 0.0, isHorizontal ? 0.0 : Offsets0.y);

	const float2 acrossUV = across * 0.5 + texCoord;
	const float2 edgeUV = float2(isHorizontal ? texCoord.x : acrossUV.x, isHorizontal ? acrossUV.y : texCoord.y);
	const float threshold = gradient * 0.25;
	EdgeSearch back = { edgeUV - alongTexel, 0.0, false };
	EdgeSearch ahead = { edgeUV + alongTexel, 0.0, false };
	static const float Steps[4] = { 1.5, 2.0, 4.0, 12.0 };
	[unroll] for (int i = 0; i < 4; ++i)
	{
		if (back.found && ahead.found)
			break;
		Search(back, -alongTexel * Steps[i], edgeLuma, threshold);
		Search(ahead, alongTexel * Steps[i], edgeLuma, threshold);
	}

	// Moves across the edge by how near its closer end is, if the luma there is on the other side of the mean.
	const float toBack = isHorizontal ? texCoord.x - back.uv.x : texCoord.y - back.uv.y;
	const float toAhead = isHorizontal ? ahead.uv.x - texCoord.x : ahead.uv.y - texCoord.y;
	const bool isBelow = luma - edgeLuma < 0.0;
	const bool isGood = toBack < toAhead ? isBelow != (back.delta < 0.0) : isBelow != (ahead.delta < 0.0);
	const float edgeOffset = isGood ? min(toBack, toAhead) * -(1.0 / (toBack + toAhead)) + 0.5 : 0.0;

	// Or by how much the pixel stands out from its neighbours, if that is more.
	const float contrast = saturate(1.0 / range * abs(mean - luma));
	const float smoothed = contrast * contrast * (contrast * -2.0 + 3.0);
	const float2 movedUV = max(smoothed * smoothed * 0.75, edgeOffset) * across + texCoord;
	const float2 uv = float2(isHorizontal ? texCoord.x : movedUV.x, isHorizontal ? movedUV.y : texCoord.y);
	return float4(Src0Tex.SampleLevel(Src0Sampler, uv, 0.0).xyz, luma);
}
#endif
