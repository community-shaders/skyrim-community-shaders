// Tiny contact shadows for small local lights such as candles: one short ray per half-resolution texel, toward the
// light that contributes most there. A single pass without blur or history, so the result is stable and only depends on
// the current frame's depth.
// Output (R16G16_FLOAT): r = occlusion of the lights flagged ContactShadow (-1 = none reaches the surface),
// g = linear view depth (0 = sky).
// The sun is covered by Bend (RaymarchCS).

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t0);
#else
Texture2D<unorm float> DepthTexture : register(t0);
#endif
RWTexture2D<float2> Output : register(u0);

#define MAX_CONTACT_LIGHTS 16  // Mirrors ScreenSpaceShadows::MAX_CONTACT_LIGHTS

struct ContactLight
{
	float3 Position;  // Camera-relative
	float InvRange;   // Shadows reach part of the light's radius
	float Intensity;
	float Strength;  // Fades out with the light's size and distance
	float2 pad;
};

cbuffer LocalContactCB : register(b1)
{
	float2 FullSize;    // Screen size in pixels, before dynamic resolution
	float2 OutputSize;  // Dispatched extent: half the render size
	float Strength;
	uint LightCount;
	uint2 pad;
	ContactLight Lights[MAX_CONTACT_LIGHTS];
};

static const float MAX_DISTANCE = 1024.0;  // View depth beyond which the shadows are too small to see. Mirrors ScreenSpaceShadows::CONTACT_MAX_DISTANCE
static const float FADE_START = 768.0;
// Trace length in units (about a third of a metre): the shadow of a cup or plate next to a candle. Longer rays cast
// furniture across the room, and those shadows vanish as soon as the object leaves the screen.
static const float REACH = 24.0;
static const float LIGHT_CLEARANCE = 16.0;  // Rays stop this far from the light, whose own candlestick or lantern would block them
static const uint STEPS = 8;

float2 RenderSize()
{
	return FullSize * FrameBuffer::DynamicResolutionParams1.xy;
}

// Camera-relative position and normal. Neighbours differ from the centre only in NDC x/y and depth, so their
// homogeneous positions are the centre's plus columns of the inverse view-projection.
float3 ReconstructPosition(int2 pixel, float depth, out float4 center)
{
	float2 uv = (float2(pixel) + 0.5) / RenderSize();
	center = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
	return center.xyz / center.w;
}

float3 ReconstructNormal(int2 pixel, float depth, float4 center, float3 position)
{
	const float4x4 m = FrameBuffer::CameraViewProjInverse;
	float4 columnX = float4(m[0][0], m[1][0], m[2][0], m[3][0]) * (2.0 / RenderSize().x);
	float4 columnY = float4(m[0][1], m[1][1], m[2][1], m[3][1]) * (-2.0 / RenderSize().y);
	float4 columnZ = float4(m[0][2], m[1][2], m[2][2], m[3][2]);
	// Per axis, the neighbour closer in depth lies on the same surface.
	float4 delta = float4(DepthTexture.Load(int3(pixel + int2(1, 0), 0)), DepthTexture.Load(int3(pixel - int2(1, 0), 0)),
					   DepthTexture.Load(int3(pixel + int2(0, 1), 0)), DepthTexture.Load(int3(pixel - int2(0, 1), 0))) -
	               depth;
	float2 side = float2(abs(delta.x) < abs(delta.y) ? 1.0 : -1.0, abs(delta.z) < abs(delta.w) ? 1.0 : -1.0);
	float4 h = center + columnX * side.x + columnZ * (side.x > 0.0 ? delta.x : delta.y);
	float4 v = center + columnY * side.y + columnZ * (side.y > 0.0 ? delta.z : delta.w);
	float3 normal = normalize(cross((h.xyz / h.w - position) * side.x, (v.xyz / v.w - position) * side.y));
	return dot(normal, position) > 0.0 ? -normal : normal;  // face the camera
}

// How much of the light is blocked near origin, which lies just off the surface.
float Trace(float3 origin, float3 lightPosition, float stepOffset)
{
	float3 toLight = lightPosition - origin;
	float distanceToLight = length(toLight);
	float rayLength = min(distanceToLight - LIGHT_CLEARANCE, REACH);
	if (rayLength <= 0.0)
		return 0.0;

	// Clip space is linear in position, so the ray is projected once and samples are interpolated.
	float4 clipStart = mul(FrameBuffer::CameraViewProj, float4(origin, 1.0));
	float4 clipStep = mul(FrameBuffer::CameraViewProj, float4(toLight * (rayLength / distanceToLight), 0.0));
	float occlusion = 0.0;
	[loop] for (uint i = 1; i <= STEPS; i++)
	{
		float t = (float(i) - stepOffset) / STEPS;
		t *= 0.5 + 0.5 * t;  // packed toward the surface, where contact detail is
		float4 clip = clipStart + clipStep * t;
		float2 uv = float2(clip.x, -clip.y) / clip.w * 0.5 + 0.5;
		if (clip.w <= 0.0 || any(uv != saturate(uv)))
			break;
		float gap = clip.w - SharedData::GetScreenDepth(DepthTexture.Load(int3(uv * RenderSize(), 0)));
		// Behind the visible surface, but not so deep that the ray passes behind a separate object in front of it.
		// Both ends are gradual, as is the end of the ray, so shadows have soft edges without extra rays.
		float minGap = max(0.5, 0.002 * clip.w);
		occlusion = max(occlusion, saturate(gap / minGap - 1.0) * saturate(2.0 - 2.0 * gap / REACH) * saturate(2.0 - 2.0 * t));
	}
	return occlusion;
}

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= OutputSize))
		return;
	int2 pixel = int2(id * 2);
	float depth = DepthTexture.Load(int3(pixel, 0));
	float viewZ = SharedData::GetScreenDepth(depth);
	float2 result = float2(0.0, min(viewZ, 60000.0));  // half-float range
	[branch] if (viewZ < MAX_DISTANCE)
	{
		float4 center;
		float3 position = ReconstructPosition(pixel, depth, center);
		// The strongest light and the runner-up. Tracing one light per texel keeps the cost the same for any number.
		float best = 0.0;
		float bestFalloff = 0.0;
		float second = 0.0;
		float total = 0.0;
		uint bestIndex = 0;
		[loop] for (uint i = 0; i < LightCount; i++)
		{
			float3 toLight = (Lights[i].Position - position) * Lights[i].InvRange;
			float falloff = saturate(1.0 - dot(toLight, toLight));
			float weight = Lights[i].Intensity * falloff * falloff;
			total += weight;
			second = max(second, min(weight, best));
			if (weight > best) {
				best = weight;
				bestFalloff = falloff;
				bestIndex = i;
			}
		}
		[branch] if (best > 0.0)
		{
			ContactLight light = Lights[bestIndex];
			float3 normal = ReconstructNormal(pixel, depth, center, position);
			// Facing away from the light: no estimate, so the upsample skips the texel. Counted as unoccluded it would leave
			// a lit rim on the shadowed floor around an object.
			if (dot(normal, light.Position - position) <= 0.0) {
				result.x = -1.0;
			} else {
				// Fades out where two lights are about equal, so there is no seam where the traced light changes.
				float share = best / total * saturate(4.0 * (best - second) / best);
				float fade = saturate((MAX_DISTANCE - viewZ) / (MAX_DISTANCE - FADE_START)) * saturate(4.0 * bestFalloff);
				// A 2x2 pattern fixed to the screen, which the upsample averages, hides the steps of the ray.
				float stepOffset = ((id.x ^ id.y) & 1u) * 0.5 + (id.y & 1u) * 0.25;
				float3 origin = position + normal * max(1.0, 0.004 * viewZ);  // off the surface, scaled with depth error
				result.x = Trace(origin, light.Position, stepOffset) * share * fade * light.Strength * Strength;
			}
		}
	}
	Output[id] = result;
}
