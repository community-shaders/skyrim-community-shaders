#ifndef LIGHT_BLEED_FIX_HLSLI
#define LIGHT_BLEED_FIX_HLSLI

namespace LightBleedFix
{
	static const uint LightFlag = (1u << 16);

	struct OccluderLight
	{
		float3 PositionWS;
		float Radius;
		uint Slot;
		uint Enabled;
		float2 Pad;
	};

	// LightBleedFix.dll binds these itself; the slots must match its kLbfFirstSlot (32).
	TextureCubeArray<float> CubeDepth : register(t32);
	StructuredBuffer<OccluderLight> Lights : register(t33);

	static const uint MaxLights = 16;
	static const float Bias = 0.01;
	// The plugin allows 48 units of flicker swing plus 16 of drift before it rebuilds a cube.
	static const float MatchDistSq = 64.0 * 64.0;

	static const float2 PcfTaps[8] = {
		float2(-0.326212, -0.405805), float2(-0.840144, -0.073580),
		float2(-0.695914, 0.457137), float2(-0.203345, 0.620716),
		float2(0.962340, -0.194983), float2(0.473434, -0.480026),
		float2(0.519456, 0.767022), float2(0.185461, -0.893124)
	};

	float GetVisibility(float3 lightPos, float3 pixelPos, float3 worldPositionOffset, SamplerState samp)
	{
		float3 lightWS = lightPos + worldPositionOffset;
		float3 pixelWS = pixelPos + worldPositionOffset;
		uint best = 0xFFFFFFFFu;
		float bestSq = MatchDistSq;

		[loop] for (uint i = 0; i < MaxLights; i++)
		{
			OccluderLight o = Lights[i];
			if (o.Enabled == 0)
				continue;

			float3 d = lightWS - o.PositionWS;
			float distSq = dot(d, d);
			if (distSq > MatchDistSq)
				continue;
			if (best == 0xFFFFFFFFu || distSq < bestSq) {
				bestSq = distSq;
				best = i;
			}
		}
		if (best == 0xFFFFFFFFu)
			return 1.0;

		OccluderLight o = Lights[best];
		float3 toPixel = pixelWS - o.PositionWS;
		// The cube stores nothing past its build radius, so a light that has grown since keeps the edge value.
		float dist = min(length(toPixel) / o.Radius, 1.0);
		float softness = o.Pad.x;

		[branch] if (softness <= 0.001)
		{
			float stored = CubeDepth.SampleLevel(samp, float4(toPixel, (float)o.Slot), 0);
			return (dist - Bias <= stored) ? 1.0 : 0.0;
		}

		float3 dir = normalize(toPixel);
		float3 up = abs(dir.z) < 0.99 ? float3(0, 0, 1) : float3(1, 0, 0);
		float3 right = normalize(cross(up, dir));
		up = cross(dir, right);

		float bias = Bias + 0.5 * softness / o.Radius;
		float lit = 0.0;
		[unroll] for (uint t = 0; t < 8; t++)
		{
			float3 d = toPixel + (right * PcfTaps[t].x + up * PcfTaps[t].y) * softness;
			float stored = CubeDepth.SampleLevel(samp, float4(d, (float)o.Slot), 0);
			lit += (dist - bias <= stored) ? 1.0 : 0.0;
		}
		return lit * 0.125;
	}
}

#endif
