// Half-resolution screen-space contact shadows for clustered local lights.
// Each texel picks ONE light per frame with probability proportional to its contribution (single-pass weighted
// reservoir) and traces only that light, so cost does not grow with the light count. The occlusion of the sampled
// light is an unbiased estimate of the contribution-weighted mean occlusion at the pixel; temporal accumulation
// per pixel averages it over the light set. Output (R16_UNORM) = weighted-mean visibility, applied to all
// clustered local light by Lighting.hlsl. The sun is not traced here: Bend (RaymarchCS) covers it.

#include "Common/FrameBuffer.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/LightLimitFix.hlsli"

#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t0);
#else
Texture2D<unorm float> DepthTexture : register(t0);
#endif
Texture2D<float> History : register(t1);
RWTexture2D<unorm float> Output : register(u0);

cbuffer LocalContactCB : register(b1)
{
	float2 FullSize;  // Screen size in pixels, before dynamic resolution
	float2 HalfSize;  // Dispatched half-resolution extent
	uint StepCount;
	float LengthScale;     // Multiplies the light-radius-based trace length
	float ThicknessScale;  // Multiplies the depth-based occluder thickness
	float Strength;
	float TemporalBlend;
	uint HistoryValid;  // 0 on the first frame and after a resize
	uint2 pad;
};

float TraceLight(float3 position, LightLimitFix::Light light, float noise)
{
	float3 toLight = light.positionWS.xyz - position;
	float distanceToLight = length(toLight);
	float3 direction = toLight / max(distanceToLight, 1e-4);
	// A quarter of the light radius reaches real contact detail without tracing across the whole lit area.
	float rayLength = min(distanceToLight, 0.25 * light.radius * LengthScale);

	float occlusion = 0.0;
	[loop] for (uint i = 0; i < StepCount; i++)
	{
		float t = (float(i) + noise) / float(StepCount);
		float3 samplePosition = position + direction * (rayLength * t * t + 2.0);  // t^2 packs samples near the receiver
		float4 clip = mul(FrameBuffer::CameraViewProj, float4(samplePosition, 1.0));
		if (clip.w <= 0.0)
			break;
		float2 uv = float2(clip.x, -clip.y) / clip.w * 0.5 + 0.5;
		if (any(uv < 0.0) || any(uv > 1.0))
			break;
		float sceneDepth = DepthTexture.Load(int3(uv * FullSize * FrameBuffer::DynamicResolutionParams1.xy, 0));
		float sceneZ = SharedData::GetScreenDepth(sceneDepth);
		float delta = clip.w - sceneZ;  // > 0: the ray is behind the visible surface
		// Depth precision drops with range, so the tolerance grows with view depth (64 units at 512) and along the ray,
		// which keeps samples near the receiver strict.
		float thickness = clamp(0.125 * clip.w, 8.0, 256.0) * ThicknessScale * (0.5 + t);
		if (delta > 0.5 && delta < thickness)
			occlusion = 1.0;
	}
	return occlusion;
}

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= HalfSize))
		return;

	// Full-resolution pixel under this half texel; the 2x2 quad is sampled in a rotating corner for temporal coverage.
	uint2 corner = uint2(SharedData::FrameCount & 1u, (SharedData::FrameCount >> 1) & 1u);
	int2 pixel = int2(id * 2 + corner);
	float depth = DepthTexture.Load(int3(pixel, 0));
	float visibility = 1.0;
	bool traced = false;

	float2 uv = (float2(pixel) + 0.5) / (FullSize * FrameBuffer::DynamicResolutionParams1.xy);
	// Sky and far geometry have no useful contact detail.
	[branch] if (depth < 1.0)
	{
		float viewZ = SharedData::GetScreenDepth(depth);
		float4 ndc = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
		float4 world = mul(FrameBuffer::CameraViewProjInverse, ndc);
		float3 position = world.xyz / world.w;

		uint clusterIndex;
		[branch] if (LightLimitFix::GetClusterIndex(uv, viewZ, clusterIndex))
		{
			LightLimitFix::LightGrid grid = LightLimitFix::lightGrid[clusterIndex];
			float total = 0.0;
			uint picked = 0xFFFFFFFFu;
			[loop] for (uint l = 0; l < grid.lightCount; l++)
			{
				uint lightIndex = LightLimitFix::lightList[grid.offset + l];
				LightLimitFix::Light light = LightLimitFix::lights[lightIndex];
				if (light.lightFlags & (LightLimitFix::LightFlags::Disabled | LightLimitFix::LightFlags::Lightning))
					continue;
				float score = dot(light.color, float3(0.2126, 0.7152, 0.0722)) * light.fade *
				              LightLimitFix::GetAttenuation(length(light.positionWS.xyz - position), light);
				if (score <= 0.0)
					continue;
				total += score;
				// Weighted reservoir: replace the pick with probability score / running total.
				float r = Random::InterleavedGradientNoise(float2(id) + float(lightIndex) * 5.588, SharedData::FrameCount);
				if (r * total < score)
					picked = lightIndex;
			}

			[branch] if (picked != 0xFFFFFFFFu)
			{
				float noise = Random::InterleavedGradientNoise(float2(id), SharedData::FrameCount + 7u);
				visibility = 1.0 - Strength * TraceLight(position, LightLimitFix::lights[picked], noise);
				traced = true;
			}

			// Reproject the previous frame's per-pixel estimate.
			[branch] if (traced && HistoryValid != 0)
			{
				float4 previousClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered,
					float4(position + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz, 1.0));
				float2 previousUV = float2(previousClip.x, -previousClip.y) / previousClip.w * 0.5 + 0.5;
				[branch] if (previousClip.w > 0.0 && all(previousUV > 0.0) && all(previousUV < 1.0))
				{
					float2 previousHalf = previousUV * (FullSize * FrameBuffer::DynamicResolutionParams1.zw) * 0.5;
					visibility = lerp(visibility, History.Load(int3(min(uint2(previousHalf), uint2(HalfSize) - 1u), 0)), TemporalBlend);
				}
			}
		}
	}

	Output[id] = visibility;
}
