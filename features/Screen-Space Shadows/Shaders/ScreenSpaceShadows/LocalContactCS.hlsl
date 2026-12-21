// Screen-space contact shadows for clustered local lights. Shadow-mapped lights are traced only a short
// way (SHADOW_MAPPED_REACH), which closes the gap their depth bias leaves at contact points (chair legs on a floor).
// main: each texel draws a fixed number of candidate lights from its cluster, picks one in proportion to its
// contribution (resampled importance sampling over a weighted reservoir) and traces only that light, so the cost
// does not grow with the light count. The picked light's occlusion estimates the contribution-weighted mean
// occlusion; aiming at a random point on the light gives soft edges.
// Temporal: accumulates main's estimate over frames, after clamping the reprojected history to the current
// neighbourhood so shadows of moving actors do not leave trails on the static surfaces under them.
// Blur: filters the accumulated result for lighting; the history stays unblurred.
// DETERMINISTIC (Medium and High quality) replaces the random estimate and Temporal: main traces every light with a
// meaningful share of the contribution, and takes its penumbra and step offsets from a 4x4 pattern fixed to the
// screen. Blur averages exactly one period of that pattern, so the result is clean within a single frame.
// FULL_RES (High, with DETERMINISTIC) runs at full instead of half resolution.
// Output (R16G16B16A16_FLOAT, DETERMINISTIC R16G16_FLOAT): r = occlusion, g = linear view depth (0 = sky), b = history length in frames (0 from main).
// The sun is covered by Bend (RaymarchCS).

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
Texture2D<float4> History : register(t1);  // Temporal: previous accumulated result
Texture2D<float4> Input : register(t2);    // Temporal: main's estimate; Blur: this frame's accumulated result
RWTexture2D<float4> Output : register(u0);

cbuffer LocalContactCB : register(b1)
{
	float2 FullSize;    // Screen size in pixels, before dynamic resolution
	float2 OutputSize;  // Dispatched extent: half the render size, or all of it with FULL_RES
	uint StepCount;
	float LengthScale;     // Multiplies the light-radius-based trace length
	float ThicknessScale;  // Multiplies the depth-based occluder thickness
	float Strength;
	float TemporalBlend;  // Upper bound on the history weight
	uint HistoryValid;    // 0 when the pass did not run last frame
	uint2 pad;
};

static const uint CANDIDATE_COUNT = 8;  // lights scored per texel; a cluster at or below this is scored in full
// Contact detail is sub-pixel beyond this view depth; the effect fades out over the last quarter.
static const float MAX_DISTANCE = 4096.0;
static const float FADE_START = 3072.0;
// Reach of a shadow-mapped light's trace: a fraction of the distance to the light, as its shadow map's texels and
// depth bias grow with that distance, and at least a few units.
static const float SHADOW_MAPPED_REACH = 0.1;
static const float SHADOW_MAPPED_REACH_MIN = 16.0;
// DETERMINISTIC traces a light only above this share of the summed contribution, which bounds the rays per pixel. Its
// occlusion fades in up to the second value so a light crossing the bound does not pop.
static const float TRACE_SHARE_MIN = 0.05;
static const float TRACE_SHARE_FULL = 0.1;

float2 RenderSize()
{
	return FullSize * FrameBuffer::DynamicResolutionParams1.xy;
}

float2 ClipToUV(float4 clip)
{
	return float2(clip.x, -clip.y) / clip.w * 0.5 + 0.5;
}

float Random01(inout uint state)
{
	return float(Random::pcg(state) >> 8) * (1.0 / 16777216.0);
}

// 4x4 Bayer index, 0-15.
uint BayerIndex(uint2 pixel)
{
	uint2 p = pixel & 3u;
	uint2 low = p & 1u, high = p >> 1;
	return 4u * ((low.x ^ low.y) * 2u + low.y) + (high.x ^ high.y) * 2u + high.y;
}

float4 PixelToNDC(int2 pixel, float depth)
{
	float2 uv = (float2(pixel) + 0.5) / RenderSize();
	return float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
}

// Camera-relative position and normal. Neighbours differ from the centre only in NDC x/y and depth, so their
// homogeneous positions are the centre's plus columns of the inverse view-projection: one matrix multiply in total.
void ReconstructSurface(int2 pixel, float depth, out float3 position, out float3 normal)
{
	const float4x4 m = FrameBuffer::CameraViewProjInverse;
	float4 center = mul(m, PixelToNDC(pixel, depth));
	float4 columnX = float4(m[0][0], m[1][0], m[2][0], m[3][0]) * (2.0 / RenderSize().x);
	float4 columnY = float4(m[0][1], m[1][1], m[2][1], m[3][1]) * (-2.0 / RenderSize().y);
	float4 columnZ = float4(m[0][2], m[1][2], m[2][2], m[3][2]);
	position = center.xyz / center.w;

	float4 h;
	h = center + columnX + columnZ * (DepthTexture.Load(int3(pixel + int2(1, 0), 0)) - depth);
	float3 px = h.xyz / h.w;
	h = center - columnX + columnZ * (DepthTexture.Load(int3(pixel - int2(1, 0), 0)) - depth);
	float3 nx = h.xyz / h.w;
	h = center + columnY + columnZ * (DepthTexture.Load(int3(pixel + int2(0, 1), 0)) - depth);
	float3 py = h.xyz / h.w;
	h = center - columnY + columnZ * (DepthTexture.Load(int3(pixel - int2(0, 1), 0)) - depth);
	float3 ny = h.xyz / h.w;

	// Per axis, take the neighbour closer to the camera distance of the centre so silhouettes do not bend the normal.
	float d = length(position);
	float3 dx = abs(length(px) - d) < abs(length(nx) - d) ? px - position : position - nx;
	float3 dy = abs(length(py) - d) < abs(length(ny) - d) ? py - position : position - ny;
	normal = normalize(cross(dx, dy));
	normal = dot(normal, position) > 0.0 ? -normal : normal;  // face the camera
}

// Returns 1 when the ray from origin (already off the surface) to target is blocked.
float TraceLight(float3 origin, float3 target, float lightRadius, bool shadowMapped, float noise)
{
	float3 toTarget = target - origin;
	float distanceToTarget = length(toTarget);
	// Trace most of the way to the light so occluders between the two are reached; stop short of the light itself,
	// whose own fixture (fire pit, lantern) would otherwise shadow everything it lights.
	float rayLength = min(0.9 * distanceToTarget, lightRadius * LengthScale);
	if (shadowMapped)
		rayLength = min(rayLength, max(SHADOW_MAPPED_REACH * distanceToTarget, SHADOW_MAPPED_REACH_MIN));
	float3 rayEnd = origin + toTarget * (rayLength / max(distanceToTarget, 1e-4));

	// Clip space is linear in position, so the ray is projected once and samples are interpolated.
	float4 clipStart = mul(FrameBuffer::CameraViewProj, float4(origin, 1.0));
	float4 clipEnd = mul(FrameBuffer::CameraViewProj, float4(rayEnd, 1.0));

	// The origin is in front of the receiver, which is the surface under it.
	float previousDelta = -1.0;
	float previousSceneZ = clipStart.w;
	uint steps = StepCount;
#if defined(DETERMINISTIC)
	// The widest t^2 step covers about 2 / steps of the ray, so more steps than twice its length in pixels would
	// only read the same depth texels again.
	if (clipEnd.w > 0.0)
		steps = clamp(uint(2.0 * min(length((ClipToUV(clipEnd) - ClipToUV(clipStart)) * RenderSize()), 1024.0)) + 1u, 4u, StepCount);
#endif
	[loop] for (uint i = 0; i < steps; i++)
	{
		float t = (float(i) + noise) / float(steps);
		float4 clip = lerp(clipStart, clipEnd, t * t);  // t^2 packs samples near the receiver
		if (clip.w <= 0.0)
			break;
		float2 uv = ClipToUV(clip);
		if (any(uv < 0.0) || any(uv > 1.0))
			break;
		float sceneZ = SharedData::GetScreenDepth(DepthTexture.Load(int3(uv * RenderSize(), 0)));
		float delta = clip.w - sceneZ;  // > 0: the ray is behind the visible surface
		// Depth precision drops with range, so both the minimum gap and the occluder thickness grow with view depth
		// (thickness 64 units at 512); thickness also grows along the ray, which keeps samples near the receiver strict.
		float minGap = max(0.5, 0.002 * clip.w);
		float thickness = clamp(0.125 * clip.w, 8.0, 256.0) * ThicknessScale * (0.5 + t);
		if (delta > minGap && delta < thickness)
			return 1.0;
		// Passed from in front of a surface to deep behind it between two samples: a hit when the surface is continuous
		// there (a solid wall thicker than the tolerance), not when the depth jumps (the ray slipped behind an edge).
		if (previousDelta <= minGap && delta >= thickness && abs(sceneZ - previousSceneZ) < 0.1 * sceneZ + 8.0)
			return 1.0;
		previousDelta = delta;
		previousSceneZ = sceneZ;
	}
	return 0.0;
}

// Contribution of a light to the receiver, 0 when it is excluded or behind the surface.
float ScoreLight(LightLimitFix::Light light, float3 position, float3 normal)
{
	// See ContactShadowExcluded. Portal/room culling (IsLightIgnored) needs the strict light data, which is not
	// bound here, so a light hidden that way can still be picked.
	if (light.lightFlags & (LightLimitFix::LightFlags::Disabled | LightLimitFix::LightFlags::Lightning | LightLimitFix::LightFlags::ContactShadowExcluded))
		return 0.0;
	float3 toLight = light.positionWS.xyz - position;
	float distanceToLight = length(toLight);
	// N.L: a light behind the surface adds no diffuse light, and tracing it would hit the receiver itself.
	float nDotL = dot(normal, toLight) / max(distanceToLight, 1e-4);
	if (nDotL <= 0.0)
		return 0.0;
	return dot(light.color, float3(0.2126, 0.7152, 0.0722)) * light.fade * nDotL * LightLimitFix::GetAttenuation(distanceToLight, light);
}

// Traces the light toward a point on a disc facing the receiver; averaged over many disc points this gives a penumbra
// that widens with the source size. sqrt(sizeBias) is the length that softens the light's inverse-square falloff.
// disc: x = squared radius fraction, y = turns.
float TraceLightDisc(LightLimitFix::Light light, float3 position, float3 normal, float viewZ, float2 disc, float noise)
{
	float3 toLight = normalize(light.positionWS.xyz - position);
	float3 tangent = normalize(abs(toLight.z) < 0.99 ? cross(toLight, float3(0, 0, 1)) : cross(toLight, float3(1, 0, 0)));
	float3 bitangent = cross(toLight, tangent);
	float angle = disc.y * Math::TAU;
	float radius = sqrt(disc.x) * clamp(sqrt(max(light.sizeBias, 0.0)), 2.0, 32.0);
	float3 target = light.positionWS.xyz + (tangent * cos(angle) + bitangent * sin(angle)) * radius;

	float3 origin = position + normal * max(1.0, 0.004 * viewZ);  // off the surface, scaled with depth error
	return TraceLight(origin, target, light.radius, (light.lightFlags & LightLimitFix::LightFlags::ShadowMapped) != 0, noise);
}

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= OutputSize))
		return;

#if defined(FULL_RES)
	int2 pixel = int2(id);
#elif defined(DETERMINISTIC)
	int2 pixel = int2(id * 2);
#else
	// Full-resolution pixel under this half texel; the 2x2 quad is sampled in a rotating corner for temporal coverage.
	uint2 corner = uint2(SharedData::FrameCount & 1u, (SharedData::FrameCount >> 1) & 1u);
	int2 pixel = int2(id * 2 + corner);
	uint rng = Random::pcg3d(uint3(id, SharedData::FrameCount)).x;
#endif
	float depth = DepthTexture.Load(int3(pixel, 0));
	float occlusion = 0.0;
	float storedDepth = 0.0;

	[branch] if (depth < 1.0)  // not sky
	{
		float viewZ = SharedData::GetScreenDepth(depth);
		storedDepth = min(viewZ, 60000.0);  // half-float range; farther pixels fail the depth weights and read as lit
		float3 position, normal;
		ReconstructSurface(pixel, depth, position, normal);

		uint clusterIndex;
		[branch] if (viewZ < MAX_DISTANCE && LightLimitFix::GetClusterIndex((float2(pixel) + 0.5) / RenderSize(), viewZ, clusterIndex))
		{
			LightLimitFix::LightGrid grid = LightLimitFix::lightGrid[clusterIndex];
			float fade = saturate((MAX_DISTANCE - viewZ) / (MAX_DISTANCE - FADE_START));
			float total = 0.0;
#if defined(DETERMINISTIC)
			[loop] for (uint s = 0; s < grid.lightCount; s++)
				total += ScoreLight(LightLimitFix::lights[LightLimitFix::lightList[grid.offset + s]], position, normal);

			uint pattern = BayerIndex(id);
			float2 disc = float2((pattern + 0.5) / 16.0, frac(pattern * 0.618034));  // golden-angle spiral
			float noise = (((pattern * 5u + 3u) & 15u) + 0.5) / 16.0;                // same 16 values, other order
			[loop] for (uint c = 0; c < grid.lightCount; c++)
			{
				LightLimitFix::Light light = LightLimitFix::lights[LightLimitFix::lightList[grid.offset + c]];
				float share = ScoreLight(light, position, normal) / max(total, 1e-20);
				[branch] if (share > TRACE_SHARE_MIN)
					occlusion += share * saturate((share - TRACE_SHARE_MIN) / (TRACE_SHARE_FULL - TRACE_SHARE_MIN)) * TraceLightDisc(light, position, normal, viewZ, disc, noise);
			}
			occlusion *= Strength * fade;
#else
			// Weighted reservoir over the candidates: each replaces the pick with probability weight / running total.
			// Candidates are drawn uniformly, so equal weights per candidate keep the pick proportional to the score.
			const bool scoreAll = grid.lightCount <= CANDIDATE_COUNT;
			const uint candidates = scoreAll ? grid.lightCount : CANDIDATE_COUNT;
			uint picked = 0xFFFFFFFFu;
			[loop] for (uint c = 0; c < candidates; c++)
			{
				uint slot = scoreAll ? c : min(uint(Random01(rng) * grid.lightCount), grid.lightCount - 1);
				uint lightIndex = LightLimitFix::lightList[grid.offset + slot];
				float score = ScoreLight(LightLimitFix::lights[lightIndex], position, normal);
				if (score <= 0.0)
					continue;
				total += score;
				if (Random01(rng) * total < score)
					picked = lightIndex;
			}

			[branch] if (picked != 0xFFFFFFFFu)
			{
				float2 disc = float2(Random01(rng), Random01(rng));
				occlusion = Strength * fade * TraceLightDisc(LightLimitFix::lights[picked], position, normal, viewZ, disc, Random01(rng));
			}
#endif
		}
	}

	Output[id] = float4(occlusion, storedDepth, 0.0, 0.0);
}

// History is clipped to mean +- HISTORY_CLIP_SIGMA standard deviations of main's estimate over a 5x5 neighbourhood
// at matching depth. A neighbourhood that is fully lit (or fully shadowed) this frame has no spread, so a shadow that
// moved away is dropped at once; noisy penumbrae have a wide spread and keep their history.
static const int CLIP_RADIUS = 2;
static const float HISTORY_CLIP_SIGMA = 1.5;

[numthreads(8, 8, 1)] void Temporal(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= OutputSize))
		return;
	float4 center = Input.Load(int3(id, 0));
	float occlusion = center.x;
	float historyLength = 0.0;

	[branch] if (center.y > 0.0 && HistoryValid != 0)
	{
		float2 moments = 0.0;
		float weight = 0.0;
		[unroll] for (int y = -CLIP_RADIUS; y <= CLIP_RADIUS; y++)
		{
			[unroll] for (int x = -CLIP_RADIUS; x <= CLIP_RADIUS; x++)
			{
				float4 value = Input.Load(int3(clamp(int2(id) + int2(x, y), 0, int2(OutputSize) - 1), 0));
				float w = ScreenSpaceShadows::LocalContactDepthWeight(value.y, center.y);
				moments += float2(value.x, value.x * value.x) * w;
				weight += w;
			}
		}
		moments /= weight;  // the centre always has weight 1
		float spread = HISTORY_CLIP_SIGMA * sqrt(max(moments.y - moments.x * moments.x, 0.0));

		// Same full-resolution pixel main traced this frame.
		uint2 corner = uint2(SharedData::FrameCount & 1u, (SharedData::FrameCount >> 1) & 1u);
		int2 pixel = int2(id * 2 + corner);
		float4 world = mul(FrameBuffer::CameraViewProjInverse, PixelToNDC(pixel, DepthTexture.Load(int3(pixel, 0))));
		float3 position = world.xyz / world.w;

		// Reproject the previous frame's estimate: bilinear over the four nearest history texels, each kept only where
		// its depth matches (disocclusion, moving actors). The history weight ramps up with the surviving history
		// length, so newly revealed areas converge quickly instead of waiting on a fixed blend.
		float4 previousClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered,
			float4(position + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz, 1.0));
		float2 previousUV = ClipToUV(previousClip);
		[branch] if (previousClip.w > 0.0 && all(previousUV > 0.0) && all(previousUV < 1.0))
		{
			float2 p = previousUV * (FullSize * FrameBuffer::DynamicResolutionParams1.zw) * 0.5 - 0.5;
			int2 base = int2(floor(p));
			float2 f = p - float2(base);
			float3 sum = 0.0;  // occlusion, history length, weight
			[unroll] for (int i = 0; i < 4; i++)
			{
				int2 o = int2(i & 1, i >> 1);
				float4 h = History.Load(int3(clamp(base + o, 0, int2(OutputSize) - 1), 0));
				float w = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y) * ScreenSpaceShadows::LocalContactDepthWeight(h.y, previousClip.w);
				sum += float3(h.x, h.z, 1.0) * w;
			}
			[branch] if (sum.z > 0.25)
			{
				float previousLength = sum.y / sum.z;
				float history = clamp(sum.x / sum.z, moments.x - spread, moments.x + spread);
				float blend = min(TemporalBlend, previousLength / (previousLength + 1.0));
				occlusion = lerp(occlusion, history, blend);
				historyLength = min(previousLength + 1.0, 32.0);
			}
		}
	}

	Output[id] = float4(occlusion, center.y, historyLength, 0.0);
}

// Depth-aware blur of the result for lighting. Low quality: 3x3, as one ray per texel is noisy even after
// accumulation. DETERMINISTIC: 5x5 with half-weight borders, so each axis sums 4 texels and every value of the 4x4
// pattern counts equally.
#if defined(DETERMINISTIC)
static const int BLUR_RADIUS = 2;
static const float BLUR_WEIGHTS[BLUR_RADIUS + 1] = { 1.0, 1.0, 0.5 };
#else
static const int BLUR_RADIUS = 1;
static const float BLUR_WEIGHTS[BLUR_RADIUS + 1] = { 1.414214, 0.707107 };
#endif

[numthreads(8, 8, 1)] void Blur(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= OutputSize))
		return;
	float4 center = Input.Load(int3(id, 0));
	float sum = 0.0;
	float weight = 0.0;
	[branch] if (center.y > 0.0)
	{
		[unroll] for (int y = -BLUR_RADIUS; y <= BLUR_RADIUS; y++)
		{
			[unroll] for (int x = -BLUR_RADIUS; x <= BLUR_RADIUS; x++)
			{
				int2 tap = clamp(int2(id) + int2(x, y), 0, int2(OutputSize) - 1);
				float4 value = Input.Load(int3(tap, 0));
				float w = BLUR_WEIGHTS[abs(x)] * BLUR_WEIGHTS[abs(y)] * ScreenSpaceShadows::LocalContactDepthWeight(value.y, center.y);
				sum += value.x * w;
				weight += w;
			}
		}
	}
	Output[id] = float4(weight > 0.0 ? sum / weight : 0.0, center.yzw);
}
