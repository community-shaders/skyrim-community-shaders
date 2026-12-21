// Half-resolution screen-space contact shadows for the two strongest clustered local lights per pixel.
// Output (RGBA16_UNORM): r/g = visibility of the first/second light, b/a = (light index + 1) / 65535, 0 = none.
// The sun is not traced here: Bend (RaymarchCS) already covers it at full resolution.

#include "Common/FrameBuffer.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/LightLimitFix.hlsli"

#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t0);
#else
Texture2D<unorm float> DepthTexture : register(t0);
#endif
Texture2D<float4> History : register(t1);
RWTexture2D<unorm float4> Output : register(u0);

cbuffer LocalContactCB : register(b1)
{
	float2 FullSize;      // Screen size in pixels, before dynamic resolution
	float2 HalfSize;      // Dispatched half-resolution extent
	uint StepCount;
	float TraceLength;    // World units
	float Thickness;      // World units
	float Strength;
	float TemporalBlend;
	uint HistoryValid;    // 0 on the first frame and after a resize
	uint2 pad;
};

static const float INV_ID_SCALE = 65535.0;

struct Pick
{
	uint index;
	float score;
};

float TraceLight(float3 position, float3 lightPosition, float noise)
{
	float3 toLight = lightPosition - position;
	float distanceToLight = length(toLight);
	float3 direction = toLight / max(distanceToLight, 1e-4);
	float rayLength = min(distanceToLight, TraceLength);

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
		if (delta > 0.5 && delta < Thickness)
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
	float4 result = float4(1, 1, 0, 0);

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
			Pick best = { 0xFFFFFFFFu, 0.0 };
			Pick second = { 0xFFFFFFFFu, 0.0 };
			[loop] for (uint l = 0; l < grid.lightCount; l++)
			{
				uint lightIndex = LightLimitFix::lightList[grid.offset + l];
				LightLimitFix::Light light = LightLimitFix::lights[lightIndex];
				if (light.lightFlags & (LightLimitFix::LightFlags::Disabled | LightLimitFix::LightFlags::Lightning))
					continue;
				float score = dot(light.color, float3(0.2126, 0.7152, 0.0722)) * light.fade *
				              LightLimitFix::GetAttenuation(length(light.positionWS.xyz - position), light);
				if (score > best.score) {
					second = best;
					best.index = lightIndex;
					best.score = score;
				} else if (score > second.score) {
					second.index = lightIndex;
					second.score = score;
				}
			}

			float noise = Random::InterleavedGradientNoise(float2(id), SharedData::FrameCount);
			float2 shadow = 1.0;
			uint2 ids = 0;
			[branch] if (best.index != 0xFFFFFFFFu)
			{
				shadow.x = 1.0 - Strength * TraceLight(position, LightLimitFix::lights[best.index].positionWS.xyz, noise);
				ids.x = best.index + 1;
			}
			[branch] if (second.index != 0xFFFFFFFFu)
			{
				shadow.y = 1.0 - Strength * TraceLight(position, LightLimitFix::lights[second.index].positionWS.xyz, frac(noise + 0.5));
				ids.y = second.index + 1;
			}

			// Reproject the previous frame's result; a slot is reused only when it traced the same light.
			[branch] if (HistoryValid != 0)
			{
				float4 previousClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered,
					float4(position + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz, 1.0));
				float2 previousUV = float2(previousClip.x, -previousClip.y) / previousClip.w * 0.5 + 0.5;
				[branch] if (previousClip.w > 0.0 && all(previousUV > 0.0) && all(previousUV < 1.0))
				{
					float2 previousHalf = previousUV * (FullSize * FrameBuffer::DynamicResolutionParams1.zw) * 0.5;
					float4 h = History.Load(int3(min(uint2(previousHalf), uint2(HalfSize) - 1u), 0));
					uint2 hIds = uint2(round(h.zw * INV_ID_SCALE));
					[unroll] for (uint s = 0; s < 2; s++)
					{
						[unroll] for (uint k = 0; k < 2; k++)
						{
							if (ids[s] != 0 && ids[s] == hIds[k]) {
								shadow[s] = lerp(shadow[s], h[k], TemporalBlend);
								break;
							}
						}
					}
				}
			}
			result = float4(shadow, float2(ids) / INV_ID_SCALE);
		}
	}

	Output[id] = result;
}
