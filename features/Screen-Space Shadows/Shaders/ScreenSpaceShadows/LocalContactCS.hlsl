// Short contact shadows for local lights such as candles, campfires and forges. The trace casts one short ray per quarter-resolution
// texel toward one of the lights that reach it. BLUR, the second pass, smooths the ray pattern into soft edges at
// half resolution. There is no history, so the result is stable and only depends on the current frame's depth.
// Output (R16G16_FLOAT): r = occlusion of the lights flagged ContactShadow (-1 = none reaches the surface),
// g = linear view depth, clamped to 60000 (half-float range).
// The sun is covered by Bend (RaymarchCS).

// SharedData's depth is never read here.
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"

#define MAX_CONTACT_LIGHTS 64  // Mirrors ScreenSpaceShadows::MAX_CONTACT_LIGHTS

#include "ScreenSpaceShadows/LocalContactConstants.hlsli"

#if defined(TERRAIN_BLENDING)
#	define SCENE_DEPTH_TYPE Texture2D<float>
#else
#	define SCENE_DEPTH_TYPE Texture2D<unorm float>
#endif

// TraceTexture: the trace's result, which only BLUR reads.
#define LOCAL_CONTACT_RESOURCES(X)                   \
	X(SHARED, ConstantBuffer, Shared, 0)             \
	X(LATCH, LocalContactConstants, LocalContact, 1) \
	X(SRV, SCENE_DEPTH_TYPE, SceneDepth, 0)          \
	X(SRV, Texture2D<float2>, TraceTexture, 1)       \
	X(UAV, RWTexture2D<float2>, Output, 0)           \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)
ORG_PUSH_BLOCK(LOCAL_CONTACT_RESOURCES(ORG_HANDLE))
LOCAL_CONTACT_RESOURCES(ORG_RESOURCE)

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

ContactLight ContactLightAt(uint a_index)
{
	// Read by offset: a static copy of the list indexed per thread would go to scratch memory on AMD.
	return OrgLatch_LocalContact.Load<ContactLight>(OrgOffset_LocalContact + 32 + 32 * a_index);
}

static const float MAX_DISTANCE = 1024.0;  // View depth beyond which the shadows are too small to see. Mirrors ScreenSpaceShadows::CONTACT_MAX_DISTANCE
static const float FADE_START = 768.0;
static const uint STEPS = 6;

// Extent of the trace result. Its texel (x, y) lies on half-resolution texel (2x, 2y).
float2 TraceSize()
{
	return ceil(LocalContact.OutputSize * 0.5);
}

#if !defined(BLUR)

float2 RenderSize()
{
	return LocalContact.FullSize;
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
	float4 delta = float4(SceneDepth.Load(int3(pixel + int2(1, 0), 0)), SceneDepth.Load(int3(pixel - int2(1, 0), 0)),
					   SceneDepth.Load(int3(pixel + int2(0, 1), 0)), SceneDepth.Load(int3(pixel - int2(0, 1), 0))) -
	               depth;
	float2 side = float2(abs(delta.x) < abs(delta.y) ? 1.0 : -1.0, abs(delta.z) < abs(delta.w) ? 1.0 : -1.0);
	float4 h = center + columnX * side.x + columnZ * (side.x > 0.0 ? delta.x : delta.y);
	float4 v = center + columnY * side.y + columnZ * (side.y > 0.0 ? delta.z : delta.w);
	float3 normal = normalize(cross((h.xyz / h.w - position) * side.x, (v.xyz / v.w - position) * side.y));
	return dot(normal, position) > 0.0 ? -normal : normal;  // face the camera
}

// How much of the light is blocked near origin, which lies just off the surface.
float Trace(float3 origin, float3 lightPosition, float reach, float stepOffset)
{
	float3 toLight = lightPosition - origin;
	float distanceToLight = length(toLight);
	// Rays stop short of the light, whose own candlestick, logs or lantern would block them.
	float rayLength = min(distanceToLight - reach * (2.0 / 3.0), reach);
	if (rayLength <= 0.0)
		return 0.0;

	// Clip space is linear in position, so the ray is projected once and samples are interpolated.
	float4 clipStart = mul(FrameBuffer::CameraViewProj, float4(origin, 1.0));
	float4 clipStep = mul(FrameBuffer::CameraViewProj, float4(toLight * (rayLength / distanceToLight), 0.0));
	float maxThickness = 1.4 * reach;  // Assumed depth of objects
	float occlusion = 0.0;
	[loop] for (uint i = 1; i <= STEPS; i++)
	{
		float t = (float(i) - stepOffset) / STEPS;
		t *= 0.5 + 0.5 * t;  // packed toward the surface, where contact detail is
		float4 clip = clipStart + clipStep * t;
		float2 uv = float2(clip.x, -clip.y) / clip.w * 0.5 + 0.5;
		if (occlusion >= 1.0 || clip.w <= 0.0 || any(uv != saturate(uv)))
			break;
		float gap = clip.w - SharedData::GetScreenDepth(SceneDepth.Load(int3(uv * RenderSize(), 0)));
		// Behind the visible surface, but not so deep that the ray passes behind a separate object in front of it.
		// Both ends are gradual, as is the end of the ray, so shadows have soft edges without extra rays.
		float minGap = max(0.5, 0.002 * clip.w);
		occlusion = max(occlusion, saturate(gap / minGap - 1.0) * saturate(2.0 - 2.0 * gap / maxThickness) * saturate(2.0 - 2.0 * t));
	}
	return occlusion;
}

groupshared int3 TileMin;  // Bounds of the group's surface positions
groupshared int3 TileMax;
groupshared uint TileLights[2];  // Bit per light that reaches the bounds

// How much light i adds to a surface, which decides its share of the rays.
float GetWeight(uint i, float3 position, float3 normal, out float falloff)
{
	const ContactLight light = ContactLightAt(i);
	float3 toLight = (light.Position - position) * light.InvRange;
	falloff = saturate(1.0 - dot(toLight, toLight));
	// Weighted by angle, as the lighting is: a flickering candle nearly level with a surface lights it little, and
	// must not switch shadows on and off across it. The margin leaves no lit gaps on the facets of a curved surface.
	float facing = saturate(dot(normal, toLight) / max(length(toLight), 1e-4) + 0.1);
	return light.Intensity * light.Strength * falloff * falloff * facing;
}

// The group has a thread per light: MAX_CONTACT_LIGHTS = 8 * 8.
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	if (index == 0) {
		TileMin = 2147483647;
		TileMax = -2147483647;
		TileLights[0] = 0;
		TileLights[1] = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	int2 pixel = int2(id * 4);
	float depth = SceneDepth.Load(int3(pixel, 0));
	float viewZ = SharedData::GetScreenDepth(depth);
	bool inside = all(float2(id) < TraceSize());
	bool traced = inside && viewZ < MAX_DISTANCE;
	float4 center = 0.0;
	float3 position = 0.0;
	[branch] if (traced)
	{
		position = ReconstructPosition(pixel, depth, center);
		int3 low = int3(floor(position));
		InterlockedMin(TileMin.x, low.x);
		InterlockedMin(TileMin.y, low.y);
		InterlockedMin(TileMin.z, low.z);
		InterlockedMax(TileMax.x, low.x + 1);
		InterlockedMax(TileMax.y, low.y + 1);
		InterlockedMax(TileMax.z, low.z + 1);
	}
	GroupMemoryBarrierWithGroupSync();

	if (index < LocalContact.LightCount && TileMin.x <= TileMax.x) {
		const ContactLight light = ContactLightAt(index);
		float3 toBounds = (clamp(light.Position, float3(TileMin), float3(TileMax)) - light.Position) * light.InvRange;
		if (dot(toBounds, toBounds) < 1.0)
			InterlockedOr(TileLights[index / 32], 1u << (index % 32));
	}
	GroupMemoryBarrierWithGroupSync();

	if (!inside)
		return;
	float2 result = float2(0.0, min(viewZ, 60000.0));  // half-float range
	[branch] if (traced && (TileLights[0] | TileLights[1]))
	{
		float3 normal = ReconstructNormal(pixel, depth, center, position);
		// 16 combinations of light, step offset and target on the light, one per texel of a 4x4 block, which BLUR cancels
		// out. Fixed to the screen, so nothing flickers.
		uint2 b = id & 3u;
		uint pattern = 4u * (((b.x ^ b.y) & 1u) * 2u + (b.y & 1u)) + ((b.x ^ b.y) >> 1) * 2u + (b.y >> 1);
		// Each light the surface faces gets a share of the block's rays that matches its share of the light. Two
		// flickering lights then blend; tracing only the stronger one would make shadows jump as they trade places.
		// One ray per texel keeps the cost the same for any number of lights.
		bool inRange = false;
		float total = 0.0;
		float falloff = 0.0;
		uint word;
		[unroll] for (word = 0; word < 2; word++)
		{
			[loop] for (uint bits = TileLights[word]; bits; bits &= bits - 1)
			{
				total += GetWeight(word * 32 + firstbitlow(bits), position, normal, falloff);
				inRange = inRange || falloff > 0.0;
			}
		}
		[branch] if (total > 0.0)
		{
			float pick = (((pattern * 11u + 5u) & 15u) + 0.5) / 16.0 * total;
			uint picked = 0;
			[unroll] for (word = 0; word < 2; word++)
			{
				[loop] for (uint bits = TileLights[word]; bits && pick >= 0.0; bits &= bits - 1)
				{
					uint i = word * 32 + firstbitlow(bits);
					float weight = GetWeight(i, position, normal, falloff);
					picked = weight > 0.0 ? i : picked;
					pick -= weight;
				}
			}
			const ContactLight light = ContactLightAt(picked);
			float3 toLight = light.Position - position;
			falloff = saturate(1.0 - dot(toLight, toLight) * light.InvRange * light.InvRange);
			toLight = normalize(toLight);
			float fade = saturate((MAX_DISTANCE - viewZ) / (MAX_DISTANCE - FADE_START)) * saturate(4.0 * falloff);
			float stepOffset = (((pattern * 7u + 3u) & 15u) + 0.5) / 16.0;
			float3 tangent = normalize(cross(toLight, abs(toLight.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0)));
			float2 disk;
			sincos(pattern * 2.399963, disk.y, disk.x);                // golden angle
			disk *= sqrt((pattern + 0.5) / 16.0) * light.Reach / 6.0;  // bigger fires cast softer shadows
			float3 target = light.Position + tangent * disk.x + cross(toLight, tangent) * disk.y;
			float3 origin = position + normal * max(1.0, 0.004 * viewZ);  // off the surface, scaled with depth error
			result.x = Trace(origin, target, light.Reach, stepOffset) * fade * light.Strength * LocalContact.Strength;
		}
		else if (inRange)
		{
			// Facing away from every light: no estimate, so the upsample skips the texel. Counted as unoccluded it would
			// leave a lit rim on the shadowed floor around an object.
			result.x = -1.0;
		}
	}
	Output[id] = result;
}
#else
// Smooths with a tent reaching 8 texels to each side. That is a 4x4 average of trace texels applied twice: it cancels
// the ray pattern and, unlike a single average, leaves no visible blocks. Only texels at a similar depth count.
groupshared float2 Texels[12 * 12];  // Trace texels the group's tents cover
groupshared uint AnyShadow;

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID, uint2 group : SV_GroupID, uint2 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	if (index == 0)
		AnyShadow = 0;
	GroupMemoryBarrierWithGroupSync();

	int2 first = int2(group * 4) - 3;
	int2 last = int2(TraceSize()) - 1;
	[unroll(3)] for (uint slot = index; slot < 12 * 12; slot += 64)
	{
		Texels[slot] = TraceTexture[clamp(first + int2(slot % 12, slot / 12), 0, last)];
		if (Texels[slot].x > 0.0)
			InterlockedOr(AnyShadow, 1);
	}
	GroupMemoryBarrierWithGroupSync();

	if (any(float2(id) >= LocalContact.OutputSize))
		return;
	float viewZ = min(SharedData::GetScreenDepth(SceneDepth.Load(int3(id * 2, 0))), 60000.0);  // half-float range
	float2 result = float2(0.0, viewZ);
	[branch] if (AnyShadow && viewZ < MAX_DISTANCE)
	{
		float tolerance = 1.0 / (0.05 * viewZ + 0.5);
		// The 8x8 trace texels start 6 (even texels) or 7 (odd texels) to the left and above.
		uint2 corner = local / 2;
		float2 start = -6.0 - float2(local & 1);
		float4 leftWeights = saturate(1.0 - abs(start.x + float4(0.0, 2.0, 4.0, 6.0)) / 8.0);
		float4 rightWeights = saturate(1.0 - abs(start.x + float4(8.0, 10.0, 12.0, 14.0)) / 8.0);
		float sum = 0.0;
		float weight = 0.0;
		[unroll] for (uint i = 0; i < 16; i++)
		{
			uint row = i / 2;
			uint slot = (corner.y + row) * 12 + corner.x + (i % 2) * 4;
			float4x2 texels = float4x2(Texels[slot], Texels[slot + 1], Texels[slot + 2], Texels[slot + 3]);
			float4 occlusion = texels._m00_m10_m20_m30;
			float4 w = saturate(1.0 - abs(start.y + 2.0 * row) / 8.0) * ((i % 2) ? rightWeights : leftWeights);
			w *= saturate(1.0 - abs(texels._m01_m11_m21_m31 - viewZ) * tolerance) * (occlusion >= 0.0);
			sum += dot(occlusion, w);
			weight += dot(w, 1.0);
		}
		// The minimum weight fades lone texels, whose estimate comes from a bad normal on an edge.
		// select: DXC makes a branch of a scalar ?:, which here costs a third of the pass.
		result.x = select(weight > 0.0, sum / max(weight, 2.0), -1.0);
	}
	Output[id] = result;
}
#endif
