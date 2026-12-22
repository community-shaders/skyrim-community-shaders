// Screen-space contact shadows for clustered local lights. Shadow-mapped lights are traced only a short
// way (SHADOW_MAPPED_REACH), which closes the gap their depth bias leaves at contact points (chair legs on a floor).
// main: traces every light with a meaningful share of the pixel's local lighting and stores the contribution-weighted
// mean occlusion. Penumbra and step offsets come from a 4x4 pattern fixed to the screen.
// Fill: completes the half-resolution result, tracing again only where the sparse rays disagree.
// Blur: averages exactly one period of that pattern, so the result is clean within a single frame, without history.
// main runs at a quarter of the render size, the others at half.
// Rays skip empty stretches with a nearest-depth pyramid and are sampled finely only where something may block them.
// Output (R16G16_FLOAT): r = occlusion (-1 = no light reaches the surface), g = linear view depth (0 = sky).
// The sun is covered by Bend (RaymarchCS).

// Dual-target (Common/OrgResources.hlsli). Under ORG the shared constant buffers and Light Limit Fix's light lists are heap reads.
// Its strict lights and shadow maps and SharedData's depth are never read here.
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"

// Mirrors ScreenSpaceShadows::LocalContactCB.
struct LocalContactConstants
{
	float2 FullSize;    // Screen size in pixels before dynamic resolution; under ORG the render size
	float2 OutputSize;  // Dispatched extent: half the render size
	float Strength;
	uint NearestDepthMips;  // Mip count of NearestDepth
	uint2 pad;
};

#if defined(TERRAIN_BLENDING)
#	define SCENE_DEPTH_TYPE Texture2D<float>
#else
#	define SCENE_DEPTH_TYPE Texture2D<unorm float>
#endif

// SceneDepth: full resolution. NearestDepth: read by main and Fill, a pyramid of the nearest depth whose mip 0 texels cover 4x4 pixels.
// Input: main's result for Fill, Fill's for Blur. LightFixtures: per light, the camera-relative bounding sphere of the object it
// belongs to (chandelier, brazier), radius 0 = none.
#define LOCAL_CONTACT_RESOURCES(X)                              \
	X(SHARED, ConstantBuffer, Shared, 0)                        \
	X(LATCH, LocalContactConstants, LocalContact, 1)            \
	X(EXTERN_LATCH, float4, LightFixtures, 3)                   \
	X(SRV, SCENE_DEPTH_TYPE, SceneDepth, 0)                     \
	X(SRV, Texture2D<float2>, Input, 1)                         \
	X(SRV, Texture2D<float>, NearestDepth, 2)                   \
	X(UAV, RWTexture2D<float2>, Output, 0)                      \
	X(EXTERN, StructuredBuffer<Light>, lights, 35)              \
	X(EXTERN, StructuredBuffer<uint>, lightList, 36)            \
	X(EXTERN, StructuredBuffer<LightGrid>, lightGrid, 37)       \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)              \
	X(UNREAD, StructuredBuffer<LocalShadowData>, LocalShadows, 102) \
	X(UNREAD, Texture2DArray<float>, LocalShadowMaps, 103)      \
	X(UNREAD_LATCH, StrictLightDataValues, StrictLightData, 3)
ORG_PUSH_BLOCK(LOCAL_CONTACT_RESOURCES(ORG_HANDLE))
LOCAL_CONTACT_RESOURCES(ORG_RESOURCE)

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/LightLimitFix.hlsli"
#include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"

#if defined(CS_ORG_BINDLESS)
float4 FixtureOf(uint lightIndex)
{
	ByteAddressBuffer fixtures = ResourceDescriptorHeap[OrgHandle_LightFixtures];
	return asfloat(fixtures.Load4(OrgOffset_LightFixtures + lightIndex * 16u));
}
#else
StructuredBuffer<float4> LightFixtures : register(t3);
float4 FixtureOf(uint lightIndex) { return LightFixtures[lightIndex]; }
#endif

// Contact detail is sub-pixel beyond this view depth; the effect fades out over the last quarter.
static const float MAX_DISTANCE = 4096.0;
static const float FADE_START = 3072.0;
static const float REACH = 0.2;  // Trace length as a fraction of the light radius
// Reach of a shadow-mapped light's trace: a fraction of the distance to the light, as its shadow map's texels and
// depth bias grow with that distance, and at least a few units.
static const float SHADOW_MAPPED_REACH = 0.1;
static const float SHADOW_MAPPED_REACH_MIN = 16.0;
// How far rays may leave the screen, as a fraction of its size. Out there the depth at the border stands in for what
// is not rendered, with confidence falling to 0 at this distance.
static const float OFF_SCREEN_REACH = 0.25;
static const float PYRAMID_TEXEL = 4.0;  // Pixels per NearestDepth mip 0 texel; matches HIZ_DOWNSAMPLE_FACTOR
static const uint SEGMENTS = 6;          // Upper bound on the ray segments tested against NearestDepth
static const uint SEGMENT_STEPS = 12;    // Upper bound on the depth samples in a segment that may be blocked
static const uint EDGE_RAYS = 2;         // Rays per light in soft edges; more are barely smoother
// A light is traced only above this share of the summed contribution, which bounds the rays per pixel. Its occlusion
// fades in up to twice the share so a light crossing the bound does not pop.
static const float TRACE_SHARE_MIN = 0.1;

float2 RenderSize()
{
#if defined(CS_ORG_BINDLESS)
	return LocalContact.FullSize;
#else
	return LocalContact.FullSize * FrameBuffer::DynamicResolutionParams1.xy;
#endif
}

uint2 SparseSize()
{
	return (uint2(LocalContact.OutputSize) + 1u) / 2u;
}

float2 ClipToUV(float4 clip)
{
	return float2(clip.x, -clip.y) / clip.w * 0.5 + 0.5;
}

// Distance outside the screen in UV, 0 inside.
float OffScreenDistance(float2 uv)
{
	float2 outside = max(-uv, uv - 1.0);
	return max(max(outside.x, outside.y), 0.0);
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

	// Device depth is linear in screen space on a plane, so per axis take the side whose two texels extrapolate to the
	// centre's depth: where an object stands on a floor, the other side belongs to the other surface.
	float4 h1 = float4(SceneDepth.Load(int3(pixel + int2(1, 0), 0)), SceneDepth.Load(int3(pixel - int2(1, 0), 0)),
		SceneDepth.Load(int3(pixel + int2(0, 1), 0)), SceneDepth.Load(int3(pixel - int2(0, 1), 0)));
	float4 h2 = float4(SceneDepth.Load(int3(pixel + int2(2, 0), 0)), SceneDepth.Load(int3(pixel - int2(2, 0), 0)),
		SceneDepth.Load(int3(pixel + int2(0, 2), 0)), SceneDepth.Load(int3(pixel - int2(0, 2), 0)));
	float4 error = abs(2.0 * h1 - h2 - depth);
	float2 side = float2(error.x < error.y ? 1.0 : -1.0, error.z < error.w ? 1.0 : -1.0);
	float4 h = center + columnX * side.x + columnZ * ((side.x > 0.0 ? h1.x : h1.y) - depth);
	float4 v = center + columnY * side.y + columnZ * ((side.y > 0.0 ? h1.z : h1.w) - depth);
	float3 dx = (h.xyz / h.w - position) * side.x;
	float3 dy = (v.xyz / v.w - position) * side.y;
	normal = normalize(cross(dx, dy));
	normal = dot(normal, position) > 0.0 ? -normal : normal;  // face the camera
}

// Smallest gap behind the visible surface that counts as occluded; grows with view depth, as depth precision drops.
float MinGap(float viewZ)
{
	return max(0.5, 0.002 * viewZ);
}

// Point on the ray for t in 0-1, in clip space. Mildly packed toward the receiver, where contact detail is.
float4 RayPoint(float4 clipStart, float4 clipEnd, float t)
{
	return lerp(clipStart, clipEnd, t * (0.5 + 0.5 * t));
}

// Nearest view depth in the pyramid texel over a pixel.
float NearestSceneZ(float2 pixel, uint level)
{
	return SharedData::GetScreenDepth(NearestDepth.Load(int3(uint2(clamp(pixel, 0.0, RenderSize() - 1.0)) / (uint(PYRAMID_TEXEL) << level), level)));
}

// Returns how surely the ray from origin (already off the surface, along normal) to target is blocked by something other
// than the fixture: 1 on screen, less for occluders assumed beyond its border.
float TraceLight(float3 origin, float3 normal, float3 target, float lightRadius, bool shadowMapped, float4 fixture, float noise)
{
	float3 toTarget = target - origin;
	float distanceToTarget = length(toTarget);
	// Contact range only: long rays find false occluders in the depth buffer. Always stop short of the light itself,
	// whose own fixture (fire pit, lantern) would otherwise shadow everything it lights.
	float rayLength = min(0.9 * distanceToTarget, lightRadius * REACH);
	if (shadowMapped)
		rayLength = min(rayLength, max(SHADOW_MAPPED_REACH * distanceToTarget, SHADOW_MAPPED_REACH_MIN));
	float3 rayEnd = origin + toTarget * (rayLength / max(distanceToTarget, 1e-4));

	// Clip space is linear in position, so the ray is projected once and samples are interpolated.
	float4 clipStart = mul(FrameBuffer::CameraViewProj, float4(origin, 1.0));
	float4 clipEnd = mul(FrameBuffer::CameraViewProj, float4(rayEnd, 1.0));

	uint segments = SEGMENTS;
	// Segments shorter than a pyramid texel would only read the same texels again.
	if (clipEnd.w > 0.0)
		segments = clamp(uint(min(length((ClipToUV(clipEnd) - ClipToUV(clipStart)) * RenderSize()), 4096.0) / PYRAMID_TEXEL) + 1u, 2u, SEGMENTS);

	// The origin is in front of the receiver, which is the surface under it.
	float previousDelta = -1.0;
	float previousSceneZ = clipStart.w;
	bool skipped = false;
	uint previousLevel = 0xFFFFFFFFu;
	float previousNearestZ = 0.0;
	float4 segmentStart = clipStart;
	[loop] for (uint i = 0; i < segments; i++)
	{
		float4 segmentEnd = RayPoint(clipStart, clipEnd, float(i + 1u) / float(segments));
		float2 startUV = ClipToUV(segmentStart);
		float2 endUV = ClipToUV(segmentEnd);
		if (segmentEnd.w <= 0.0 || OffScreenDistance(startUV) >= OFF_SCREEN_REACH)
			break;
		float2 startPixel = startUV * RenderSize();
		float2 endPixel = endUV * RenderSize();
		float2 extent = abs(endPixel - startPixel);
		float extentPixels = max(extent.x, extent.y);

		// Skip segments that stay in front of everything they cross on screen, so thin occluders cannot fall between samples.
		// The texels under both ends are at least as wide as the segment, so they cover it but for a cut corner.
		uint level = min(uint(ceil(log2(max(extentPixels / PYRAMID_TEXEL, 1.0)))), LocalContact.NearestDepthMips - 1u);
		if (level != previousLevel)
			previousNearestZ = NearestSceneZ(startPixel, level);
		float nearestZ = NearestSceneZ(endPixel, level);
		bool clear = max(segmentStart.w, segmentEnd.w) - min(previousNearestZ, nearestZ) <= MinGap(segmentEnd.w);
		previousLevel = level;
		previousNearestZ = nearestZ;
		if (clear) {
			skipped = true;
			segmentStart = segmentEnd;
			continue;
		}
		if (skipped) {
			previousSceneZ = SharedData::GetScreenDepth(SceneDepth.Load(int3(startPixel, 0)));
			previousDelta = segmentStart.w - previousSceneZ;
			skipped = false;
		}

		uint steps = clamp(uint(min(extentPixels, 256.0)) + 1u, 1u, SEGMENT_STEPS);
		[loop] for (uint k = 0; k < steps; k++)
		{
			float t = (float(i) + (float(k) + noise) / float(steps)) / float(segments);
			float4 clip = RayPoint(clipStart, clipEnd, t);
			float2 uv = ClipToUV(clip);
			float offScreen = OffScreenDistance(uv);
			uv = clamp(uv, 0.0, 1.0 - 1.0 / RenderSize());
			float depth = SceneDepth.Load(int3(uv * RenderSize(), 0));
			float sceneZ = SharedData::GetScreenDepth(depth);
			float delta = clip.w - sceneZ;  // > 0: the ray is behind the visible surface
			// Depth only shows an occluder's front. Assume it reaches back a fraction of the ray: more would shadow surfaces far
			// behind it, less would leave holes in the shadows of deep ones such as shelves. Shadow-mapped lights need only the
			// contact.
			float thickness = max((shadowMapped ? 0.25 : 0.8) * rayLength, 2.0 * MinGap(clip.w));
			float minGap = MinGap(clip.w);
			// Or passed from in front of a surface to deep behind it between two samples: a hit when the surface is continuous
			// there (a solid wall thicker than the tolerance), not when the depth jumps (the ray slipped behind an edge).
			bool crossed = previousDelta <= minGap && delta >= thickness && abs(sceneZ - previousSceneZ) < thickness;
			[branch] if ((delta > minGap && delta < thickness) || crossed)
			{
				float4 occluder = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
				float3 occluderPosition = occluder.xyz / occluder.w;
				// At the border the receiver's own surface would block rays that pass behind its last visible point, so there
				// the occluder has to stand off that surface.
				if (distance(occluderPosition, fixture.xyz) > fixture.w && (offScreen <= 0.0 || dot(occluderPosition - origin, normal) > 0.0))
					return saturate(1.0 - offScreen / OFF_SCREEN_REACH);
			}
			previousDelta = delta;
			previousSceneZ = sceneZ;
		}
		segmentStart = segmentEnd;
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
float TraceLightDisc(LightLimitFix::Light light, float4 fixture, float3 position, float3 normal, float viewZ, float2 disc, float noise)
{
	float3 toLight = normalize(light.positionWS.xyz - position);
	float3 tangent = normalize(abs(toLight.z) < 0.99 ? cross(toLight, float3(0, 0, 1)) : cross(toLight, float3(1, 0, 0)));
	float3 bitangent = cross(toLight, tangent);
	float angle = disc.y * Math::TAU;
	float radius = sqrt(disc.x) * clamp(sqrt(max(light.sizeBias, 0.0)), 2.0, 32.0);
	float3 target = light.positionWS.xyz + (tangent * cos(angle) + bitangent * sin(angle)) * radius;

	float3 origin = position + normal * max(1.0, 0.004 * viewZ);  // off the surface, scaled with depth error
	bool shadowMapped = (light.lightFlags & LightLimitFix::LightFlags::ShadowMapped) != 0;
	// A shadow-mapped light's rays are too short to hit its fixture wrongly, and its fixture's contact is wanted.
	return TraceLight(origin, normal, target, light.radius, shadowMapped, shadowMapped ? 0.0 : fixture, noise);
}

// Occlusion (r) and depth (g) of a pixel as described for Output, averaged over rayCount rays per light.
// pattern: index in a 4x4 block of texels, which together cover the light's disc with 16 * rayCount points.
float2 TracePixel(int2 pixel, uint pattern, uint rayCount)
{
	float depth = SceneDepth.Load(int3(pixel, 0));
	if (depth >= 1.0)  // sky
		return 0.0;

	float viewZ = SharedData::GetScreenDepth(depth);
	float storedDepth = min(viewZ, 60000.0);  // half-float range; farther pixels fail the depth weights and read as lit
	uint clusterIndex;
	if (viewZ >= MAX_DISTANCE || !LightLimitFix::GetClusterIndex((float2(pixel) + 0.5) / RenderSize(), viewZ, clusterIndex))
		return float2(0.0, storedDepth);

	float3 position, normal;
	ReconstructSurface(pixel, depth, position, normal);
	LightLimitFix::LightGrid grid = LightLimitFix::lightGrid[clusterIndex];
	float total = 0.0;
	[loop] for (uint s = 0; s < grid.lightCount; s++)
		total += ScoreLight(LightLimitFix::lights[LightLimitFix::lightList[grid.offset + s]], position, normal);
	// Facing away from every light: not an estimate, so the blur and upsample skip it. Counted as unoccluded it would
	// leave a lit rim on the shadowed floor around an object.
	if (total <= 0.0)
		return float2(-1.0, storedDepth);

	float occlusion = 0.0;
	[loop] for (uint c = 0; c < grid.lightCount; c++)
	{
		uint lightIndex = LightLimitFix::lightList[grid.offset + c];
		LightLimitFix::Light light = LightLimitFix::lights[lightIndex];
		float share = ScoreLight(light, position, normal) / total;
		[branch] if (share > TRACE_SHARE_MIN)
		{
			float blocked = 0.0;
			[loop] for (uint ray = 0; ray < rayCount; ray++)
			{
				// Golden-angle spiral, with a pixel's rays spread evenly around the disc: a pair on opposite sides cancels most
				// of the error of a straight shadow edge. The step offset takes the same 16 values in another order.
				float2 disc = float2((pattern + (ray + 0.5) / rayCount) / 16.0, frac(pattern * 0.618034 + float(ray) / rayCount));
				float noise = frac((((pattern + 3u) & 15u) + 0.5) / 16.0 + ray * 0.618034);
				blocked += TraceLightDisc(light, FixtureOf(lightIndex), position, normal, viewZ, disc, noise);
			}
			occlusion += share * saturate(share / TRACE_SHARE_MIN - 1.0) * blocked / rayCount;
		}
	}
	float fade = saturate((MAX_DISTANCE - viewZ) / (MAX_DISTANCE - FADE_START));
	return float2(occlusion * LocalContact.Strength * fade, storedDepth);
}

// Sparse pass at a quarter of the render size: one ray per light.
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (all(id < SparseSize()))
		Output[id] = TracePixel(int2(id * 4), BayerIndex(id), 1);
}

	// Fills each half-resolution texel from the 4x4 sparse texels around it (one pattern period) when they agree and lie at
	// its depth, which is most of the screen. Otherwise traces it: with one ray at depth edges, and with more in soft
	// shadow edges, where 16 light samples per block would show as stair steps.
	[numthreads(8, 8, 1)] void Fill(uint2 id : SV_DispatchThreadID)
{
	if (any(float2(id) >= LocalContact.OutputSize))
		return;
	int2 pixel = int2(id * 2);
	float viewZ = min(SharedData::GetScreenDepth(SceneDepth.Load(int3(pixel, 0))), 60000.0);
	float low = 1.0;
	float high = -1.0;
	float sum = 0.0;
	float nearest = 1e6;
	float farthest = 0.0;
	[unroll] for (int y = -1; y <= 2; y++)
	{
		[unroll] for (int x = -1; x <= 2; x++)
		{
			float2 value = Input.Load(int3(clamp(int2(id >> 1) + int2(x, y), 0, int2(SparseSize()) - 1), 0));
			low = min(low, value.x);
			high = max(high, value.x);
			sum += value.x;
			nearest = min(nearest, value.y);
			farthest = max(farthest, value.y);
		}
	}
	bool agree = high - low <= 0.1;
	[branch] if (agree && min(ScreenSpaceShadows::LocalContactDepthWeight(nearest, viewZ), ScreenSpaceShadows::LocalContactDepthWeight(farthest, viewZ)) > 0.0)
		Output[id] = float2(sum / 16.0, viewZ);
	else Output[id] = TracePixel(pixel, BayerIndex(id), agree ? 1 : EDGE_RAYS);
}

// Depth-aware blur of the result for lighting: 5x5 with half-weight borders, so each axis sums 4 texels and every value
// of the 4x4 pattern counts equally.
static const int BLUR_RADIUS = 2;
static const float BLUR_WEIGHTS[BLUR_RADIUS + 1] = { 1.0, 1.0, 0.5 };

[numthreads(8, 8, 1)] void Blur(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= LocalContact.OutputSize))
		return;
	float2 center = Input.Load(int3(id, 0));
	float sum = 0.0;
	float weight = 0.0;
	[branch] if (center.y > 0.0 && center.x >= 0.0)
	{
		[unroll] for (int y = -BLUR_RADIUS; y <= BLUR_RADIUS; y++)
		{
			[unroll] for (int x = -BLUR_RADIUS; x <= BLUR_RADIUS; x++)
			{
				int2 tap = clamp(int2(id) + int2(x, y), 0, int2(LocalContact.OutputSize) - 1);
				float2 value = Input.Load(int3(tap, 0));
				float w = BLUR_WEIGHTS[abs(x)] * BLUR_WEIGHTS[abs(y)] * ScreenSpaceShadows::LocalContactDepthWeight(value.y, center.y) * (value.x >= 0.0);
				sum += value.x * w;
				weight += w;
			}
		}
	}
	Output[id] = float2(weight > 0.0 ? sum / weight : center.x, center.y);
}
