// Half-resolution screen-space contact shadows for clustered local lights without a shadow map.
// main: each texel picks one light per frame with probability proportional to its contribution (weighted reservoir)
// and traces only that light, so the trace cost does not grow with the light count. The picked light's occlusion is
// an unbiased estimate of the contribution-weighted mean occlusion; per-pixel temporal accumulation averages it.
// Blur: filters the accumulated result for lighting; the history stays unblurred.
// Output (R16G16_FLOAT): r = occlusion, g = linear view depth (0 = sky). The sun is covered by Bend (RaymarchCS).

#include "Common/FrameBuffer.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/LightLimitFix.hlsli"
#include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"

#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t0);
#else
Texture2D<unorm float> DepthTexture : register(t0);
#endif
Texture2D<float2> History : register(t1);      // main: previous accumulated result
Texture2D<float2> Accumulated : register(t2);  // Blur: this frame's accumulated result
RWTexture2D<float2> Output : register(u0);

cbuffer LocalContactCB : register(b1)
{
	float2 FullSize;  // Screen size in pixels, before dynamic resolution
	float2 HalfSize;  // Dispatched half-resolution extent
	uint StepCount;
	float LengthScale;     // Multiplies the light-radius-based trace length
	float ThicknessScale;  // Multiplies the depth-based occluder thickness
	float Strength;
	float TemporalBlend;
	uint HistoryValid;  // 0 when the pass did not run last frame
	uint2 pad;
};

float2 RenderSize()
{
	return FullSize * FrameBuffer::DynamicResolutionParams1.xy;
}

float2 ClipToUV(float4 clip)
{
	return float2(clip.x, -clip.y) / clip.w * 0.5 + 0.5;
}

float3 ReconstructPosition(int2 pixel, float depth)
{
	float2 uv = (float2(pixel) + 0.5) / RenderSize();
	float4 world = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
	return world.xyz / world.w;
}

// Normal from depth: per axis, take the neighbour closer in depth so silhouettes do not bend it.
float3 ReconstructNormal(int2 pixel, float3 position)
{
	float3 px = ReconstructPosition(pixel + int2(1, 0), DepthTexture.Load(int3(pixel + int2(1, 0), 0)));
	float3 nx = ReconstructPosition(pixel - int2(1, 0), DepthTexture.Load(int3(pixel - int2(1, 0), 0)));
	float3 py = ReconstructPosition(pixel + int2(0, 1), DepthTexture.Load(int3(pixel + int2(0, 1), 0)));
	float3 ny = ReconstructPosition(pixel - int2(0, 1), DepthTexture.Load(int3(pixel - int2(0, 1), 0)));
	float d = length(position);  // camera-relative, so this is distance from the camera
	float3 dx = abs(length(px) - d) < abs(length(nx) - d) ? px - position : position - nx;
	float3 dy = abs(length(py) - d) < abs(length(ny) - d) ? py - position : position - ny;
	float3 normal = normalize(cross(dx, dy));
	return dot(normal, position) > 0.0 ? -normal : normal;  // positions are camera-relative: face the camera
}

// Returns 1 when the ray toward the light is blocked. origin is already pushed off the surface along its normal.
float TraceLight(float3 origin, LightLimitFix::Light light, float noise)
{
	float3 toLight = light.positionWS.xyz - origin;
	float distanceToLight = length(toLight);
	float3 direction = toLight / max(distanceToLight, 1e-4);
	// A quarter of the light radius reaches real contact detail without tracing across the whole lit area.
	float rayLength = min(distanceToLight, 0.25 * light.radius * LengthScale);

	[loop] for (uint i = 0; i < StepCount; i++)
	{
		float t = (float(i) + noise) / float(StepCount);
		float3 samplePosition = origin + direction * (rayLength * t * t);  // t^2 packs samples near the receiver
		float4 clip = mul(FrameBuffer::CameraViewProj, float4(samplePosition, 1.0));
		if (clip.w <= 0.0)
			break;
		float2 uv = ClipToUV(clip);
		if (any(uv < 0.0) || any(uv > 1.0))
			break;
		float sceneDepth = DepthTexture.Load(int3(uv * RenderSize(), 0));
		float sceneZ = SharedData::GetScreenDepth(sceneDepth);
		float delta = clip.w - sceneZ;  // > 0: the ray is behind the visible surface
		// Depth precision drops with range, so both the minimum gap and the occluder thickness grow with view depth
		// (thickness 64 units at 512); thickness also grows along the ray, which keeps samples near the receiver strict.
		float minGap = max(0.5, 0.002 * clip.w);
		float thickness = clamp(0.125 * clip.w, 8.0, 256.0) * ThicknessScale * (0.5 + t);
		if (delta > minGap && delta < thickness)
			return 1.0;
	}
	return 0.0;
}

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= HalfSize))
		return;

	// Full-resolution pixel under this half texel; the 2x2 quad is sampled in a rotating corner for temporal coverage.
	uint2 corner = uint2(SharedData::FrameCount & 1u, (SharedData::FrameCount >> 1) & 1u);
	int2 pixel = int2(id * 2 + corner);
	float depth = DepthTexture.Load(int3(pixel, 0));
	float occlusion = 0.0;
	float storedDepth = 0.0;

	float2 uv = (float2(pixel) + 0.5) / RenderSize();
	[branch] if (depth < 1.0)  // not sky
	{
		float viewZ = SharedData::GetScreenDepth(depth);
		storedDepth = min(viewZ, 60000.0);  // half-float range; farther pixels fail the depth weights and read as lit
		float3 position = ReconstructPosition(pixel, depth);
		float3 normal = ReconstructNormal(pixel, position);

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
				// Shadow-mapped lights are already shadowed. Portal/room culling (IsLightIgnored) needs the strict light
				// data, which is not bound here, so a light hidden that way can still be picked.
				if (light.lightFlags & (LightLimitFix::LightFlags::Disabled | LightLimitFix::LightFlags::Lightning |
										   LightLimitFix::LightFlags::Shadow | LightLimitFix::LightFlags::LocalShadow))
					continue;
				float3 toLight = light.positionWS.xyz - position;
				float distanceToLight = length(toLight);
				// Weight by N.L: a light behind the surface adds no diffuse light, and tracing it would hit the receiver itself.
				float nDotL = dot(normal, toLight) / max(distanceToLight, 1e-4);
				if (nDotL <= 0.0)
					continue;
				float score = dot(light.color, float3(0.2126, 0.7152, 0.0722)) * light.fade * nDotL *
				              LightLimitFix::GetAttenuation(distanceToLight, light);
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
				float3 origin = position + normal * max(1.0, 0.004 * viewZ);  // off the surface, scaled with depth error
				occlusion = Strength * TraceLight(origin, LightLimitFix::lights[picked], noise);
			}

			// Reproject the previous frame's per-pixel estimate; reject it where the depth there disagrees (disocclusion, moving actors).
			[branch] if (HistoryValid != 0)
			{
				float4 previousClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered,
					float4(position + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz, 1.0));
				float2 previousUV = ClipToUV(previousClip);
				[branch] if (previousClip.w > 0.0 && all(previousUV > 0.0) && all(previousUV < 1.0))
				{
					float2 previousHalf = previousUV * (FullSize * FrameBuffer::DynamicResolutionParams1.zw) * 0.5;
					float2 history = History.Load(int3(min(uint2(previousHalf), uint2(HalfSize) - 1u), 0));
					if (abs(history.y - previousClip.w) < 0.05 * previousClip.w + 4.0)
						occlusion = lerp(occlusion, history.x, TemporalBlend);
				}
			}
		}
	}

	Output[id] = float2(occlusion, storedDepth);
}

	// 3x3 depth-aware blur of the accumulated result: one ray per texel per frame is noisy even after accumulation.
	[numthreads(8, 8, 1)] void Blur(uint2 id : SV_DispatchThreadID)
{
	if (any(float2(id) >= HalfSize))
		return;
	float2 center = Accumulated.Load(int3(id, 0));
	float sum = 0.0;
	float weight = 0.0;
	[branch] if (center.y > 0.0)
	{
		[unroll] for (int y = -1; y <= 1; y++)
		{
			[unroll] for (int x = -1; x <= 1; x++)
			{
				int2 tap = clamp(int2(id) + int2(x, y), 0, int2(HalfSize) - 1);
				float2 value = Accumulated.Load(int3(tap, 0));
				float w = (x == 0 && y == 0 ? 2.0 : 1.0) * ScreenSpaceShadows::LocalContactDepthWeight(value.y, center.y);
				sum += value.x * w;
				weight += w;
			}
		}
	}
	Output[id] = float2(weight > 0.0 ? sum / weight : 0.0, center.y);
}
