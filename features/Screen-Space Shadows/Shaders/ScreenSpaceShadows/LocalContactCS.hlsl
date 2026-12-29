// Shadows of local lights such as candles, campfires and forges for the last stretch in front of a surface, where they have
// no shadow map. Every texel follows the way to the two lights that add most to its surface and takes the surfaces that the
// depth buffer shows there as discs, which block the light if they cover its direction. A disc stands for the area around a
// sample, so few samples are enough. There is no history, and the pattern of the samples does not change over time, so the
// result is stable and only depends on the current frame's depth.
//
// Three passes at half resolution, before lighting:
//   SURFACES  view depth and normal of each texel (R32G32_UINT)
//   default   the two lights of each texel and their visibility, with one of 16 shifts of the samples (R32_UINT, see Pack)
//   BLUR      averages the 16 shifts over 4x4 texels on the same surface
//
// The result holds each light's index with its visibility, so that a shadow only darkens the light that is blocked. All
// other lights keep their light. It is read by ScreenSpaceShadows.hlsli (R32G32_UINT):
//   x = the indices of the two lights in 10 bits each
//   y = linear view depth as a half float, then the two visibilities in 8 bits each
// The sun is covered by Bend (RaymarchCS).

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/LightLimitFix.hlsli"

#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t0);
#else
Texture2D<unorm float> DepthTexture : register(t0);
#endif
Texture2D<uint2> Surfaces : register(t1);
Texture2D<uint> Traced : register(t2);

cbuffer LocalContactCB : register(b1)
{
	float2 FullSize;    // Screen size in pixels, before dynamic resolution
	float2 OutputSize;  // Half the render size
	float Strength;
	float Thickness;  // Assumed depth of objects, in units
	float Distance;   // How far from a surface objects shadow it, in units
	float pad;
};

static const float MAX_DISTANCE = 4096.0;  // View depth beyond which the shadows are too small to see. Mirrors ScreenSpaceShadows::CONTACT_MAX_DISTANCE
static const float FADE_START = 3072.0;
static const uint NO_LIGHT = 1023;  // Mirrors LightLimitFix::NO_CONTACT_LIGHT

float2 GetRenderSize()
{
	return FullSize * FrameBuffer::DynamicResolutionParams1.xy;
}

// The pixel whose surface a texel stands for.
int2 GetPixel(int2 id)
{
	return min(id * 2 + 1, int2(GetRenderSize()) - 1);
}

// Camera-relative position at view depth 1 is Corner + uv.x * Across + uv.y * Down.
static float3 Corner, Across, Down;

float3 Unproject(float2 uv)
{
	static const float DEPTH = 0.5;  // At the far plane the inverse matrix is too imprecise
	float4 h = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, DEPTH, 1.0));
	return h.xyz / (h.w * SharedData::GetScreenDepth(DEPTH));
}

void LoadCamera()
{
	Corner = Unproject(0.0);
	Across = Unproject(float2(1.0, 0.0)) - Corner;
	Down = Unproject(float2(0.0, 1.0)) - Corner;
}

float3 GetPosition(int2 id, float viewZ)
{
	float2 uv = (float2(GetPixel(id)) + 0.5) / GetRenderSize();
	return (Corner + uv.x * Across + uv.y * Down) * viewZ;
}

// Octahedral, 16 bits each
uint PackNormal(float3 n)
{
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	float2 e = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * (n.xy >= 0.0 ? 1.0 : -1.0);
	uint2 q = uint2(round((e * 0.5 + 0.5) * 65535.0));
	return q.x | q.y << 16;
}

float3 UnpackNormal(uint packed)
{
	float2 e = float2(packed & 0xFFFF, packed >> 16) / 65535.0 * 2.0 - 1.0;
	float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
	float fold = saturate(-n.z);
	n.xy += n.xy >= 0.0 ? -fold : fold;
	return normalize(n);
}

// A light's index in 10 bits and its visibility in 6. A texel holds two.
uint Pack(uint light, float visibility)
{
	return light << 6 | uint(round(visibility * 63.0));
}

#if defined(SURFACES)

RWTexture2D<uint2> Output : register(u0);

// Neighbours differ from the centre only in NDC x/y and depth, so their homogeneous positions are the centre's plus
// columns of the inverse view-projection.
float3 GetNormal(int2 pixel, float depth, float4 center, float3 position)
{
	const float4x4 m = FrameBuffer::CameraViewProjInverse;
	float4 columnX = float4(m[0][0], m[1][0], m[2][0], m[3][0]) * (2.0 / GetRenderSize().x);
	float4 columnY = float4(m[0][1], m[1][1], m[2][1], m[3][1]) * (-2.0 / GetRenderSize().y);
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

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= OutputSize))
		return;
	int2 pixel = GetPixel(id);
	float depth = DepthTexture.Load(int3(pixel, 0));
	float2 uv = (float2(pixel) + 0.5) / GetRenderSize();
	float4 homogeneous = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
	Output[id] = uint2(asuint(SharedData::GetScreenDepth(depth)), PackNormal(GetNormal(pixel, depth, homogeneous, homogeneous.xyz / homogeneous.w)));
}

#elif defined(BLUR)

RWTexture2D<uint2> Output : register(u0);

static const int RADIUS = 2;

struct Texel
{
	float3 position;
	uint traced;
};
static const uint GROUP = 8, SIDE = GROUP + 2 * RADIUS;
groupshared Texel Texels[SIDE][SIDE];

[numthreads(GROUP, GROUP, 1)] void main(uint2 id : SV_DispatchThreadID, uint2 local : SV_GroupThreadID, uint2 group : SV_GroupID, uint index : SV_GroupIndex) {
	LoadCamera();
	int2 last = int2(OutputSize) - 1;
	[unroll] for (uint n = 0; n < 3; n++)
	{
		uint i = index + n * GROUP * GROUP;
		if (i < SIDE * SIDE) {
			int2 at = int2(i % SIDE, i / SIDE), texel = clamp(int2(group * GROUP) + at - RADIUS, 0, last);
			Texels[at.y][at.x].position = GetPosition(texel, asfloat(Surfaces[texel].x));
			Texels[at.y][at.x].traced = Traced[texel];
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (any(int2(id) > last))
		return;

	int2 center = int2(local) + RADIUS;
	float3 position = Texels[center.y][center.x].position;
	uint traced = Texels[center.y][center.x].traced;
	uint2 surface = Surfaces[id], lights = uint2(traced >> 6 & 1023, traced >> 22);
	float viewZ = asfloat(surface.x);
	float2 visibility = float2(traced & 63, traced >> 16 & 63) / 63.0;
	[branch] if (any(lights != NO_LIGHT))
	{
		float3 normal = UnpackNormal(surface.y);
		float2 sum = 0.0, weights = 0.0;
		[unroll] for (int y = -RADIUS; y <= RADIUS; y++)
			[unroll] for (int x = -RADIUS; x <= RADIUS; x++)
		{
			Texel other = Texels[center.y + y][center.x + x];
			// Half the weight at the border makes the filter 4 texels wide, one period of the samples' shifts
			float weight = (abs(x) == RADIUS ? 0.5 : 1.0) * (abs(y) == RADIUS ? 0.5 : 1.0) * saturate(2.0 - abs(dot(other.position - position, normal)) / (0.004 * viewZ));
			uint2 found = uint2(other.traced >> 6 & 1023, other.traced >> 22);
			float2 through = float2(other.traced & 63, other.traced >> 16 & 63) / 63.0;
			// A neighbour may have the same light in the other place
			sum += weight * (found == lights ? through : found.yx == lights ? through.yx :
																			  0.0);
			weights += weight * float2(found == lights || found.yx == lights);
		}
		visibility = weights > 0.0 ? sum / max(weights, 1e-6) : visibility;
	}
	uint2 stored = uint2(round(saturate(visibility) * 255.0));
	Output[id] = uint2(lights.x | lights.y << 10, f32tof16(min(viewZ, 60000.0)) | stored.x << 16 | stored.y << 24);
}

#else

RWTexture2D<uint> Output : register(u0);

struct ContactLight
{
	float3 Position;  // Camera-relative, without flicker
	float InvRadius;
	float Intensity;  // Without flicker; 0 for lights that cast no contact shadows
	float FadeZone;   // LightLimitFix::Light::fadeZone without flicker
	float SizeBias;   // As in LightLimitFix::Light
	uint LightFlags;
};
StructuredBuffer<ContactLight> ContactLights : register(t3);  // Same order as LightLimitFix::lights

struct Choice
{
	uint2 Lights;    // The two lights that add most to the surface, NO_LIGHT for none
	float3 Weights;  // Theirs and that of the third
};

// Lights that the game limits to other rooms can be among them, as the depth buffer does not tell the room of a surface. In
// practice they hardly ever outshine those of the room.
Choice ChooseLights(LightLimitFix::LightGrid cluster, float3 position, float3 normal)
{
	Choice choice = { uint2(NO_LIGHT, NO_LIGHT), float3(0.0, 0.0, 0.0) };
	[loop] for (uint i = 0; i < cluster.lightCount; i++)
	{
		uint index = LightLimitFix::lightList[cluster.offset + i];
		ContactLight contact = ContactLights[index];
		float3 toLight = contact.Position - position;
		float range = length(toLight);
		[branch] if (contact.Intensity <= 0.0 || range * contact.InvRadius >= 1.0) continue;
		// As bright as the lighting draws it, but without its flicker, which would show in the choice.
		LightLimitFix::Light light = (LightLimitFix::Light)0;
		light.sizeBias = contact.SizeBias;
		light.lightFlags = contact.LightFlags;
		light.invRadius = contact.InvRadius;
		light.radius = 1.0 / contact.InvRadius;
		light.fadeZone = contact.FadeZone;
		// A light nearly level with a surface lights it little. The margin leaves no lit gaps on the facets of a curved surface.
		float facing = saturate(dot(normal, toLight) / max(range, 1e-2) + 0.1);
		float weight = contact.Intensity * LightLimitFix::GetAttenuation(range, light) * facing;
		if (weight > choice.Weights.x) {
			choice.Weights = float3(weight, choice.Weights.xy);
			choice.Lights = uint2(index, choice.Lights.x);
		} else if (weight > choice.Weights.y) {
			choice.Weights.yz = float2(weight, choice.Weights.y);
			choice.Lights.y = index;
		} else {
			choice.Weights.z = max(choice.Weights.z, weight);
		}
	}
	return choice;
}

// How much of a light gets through. shift: place of the samples within their steps, from 0 to 1.
float Trace(float3 origin, float3 normal, float viewZ, ContactLight light, float shift)
{
	static const uint STEPS = 8;
	static const float DISC_SIZE = 0.43;  // Radius of a disc in steps. This and the default thickness fit ray traced area lights best
	float3 toLight = light.Position - origin;
	float range = length(toLight);
	toLight /= max(range, 1e-2);
	// The candlestick, logs or lantern of a light would block it in all directions, so what is this close to it does not count.
	float fixture = clamp(0.0625 / light.InvRadius, 16.0, 32.0);
	float way = min(range - fixture, Distance);
	if (way <= 0.0)
		return 1.0;

	float3 view = -normalize(origin);
	float4 start = mul(FrameBuffer::CameraViewProj, float4(origin, 1.0)), slope = mul(FrameBuffer::CameraViewProj, float4(toLight, 0.0));
	float blocked = 0.0;
	[loop] for (uint i = 0; i < STEPS && blocked < 1.0; i++)
	{
		// The samples are densest at the surface, where shadows are sharpest
		float part = (float(i) + shift) / float(STEPS), along = part * part * way;
		float radius = way * (2.0 * part + 1.0 / float(STEPS)) / float(STEPS) * DISC_SIZE;
		float4 clip = start + slope * along;
		if (clip.w < SharedData::CameraData.y)
			break;
		float2 uv = float2(clip.x, -clip.y) / clip.w * 0.5 + 0.5;
		if (any(uv != saturate(uv)))
			break;
		// Shadows fade out toward the edge of the screen, where the objects that cast them disappear
		float2 border = saturate(1.0 - 5.0 * min(uv, 1.0 - uv));
		float edge = max(border.x, border.y);

		int2 texel = int2(uv * OutputSize);
		uint2 surface = Surfaces[texel];
		float there = asfloat(surface.x), gap = clip.w - there;
		bool hit = gap > max(0.12, 0.002 * viewZ) && gap < Thickness;
		float reach = along, left = range - along;  // From what blocks the light to the surface and to the light

		float3 offset = GetPosition(texel, there) - origin;
		float squared = dot(offset, offset);
		if (!hit && squared < min(Distance * Distance, range * range) && dot(offset, normal) > 0.0) {
			float inverse = rsqrt(max(squared, 1e-4));
			float3 direction = offset * inverse, facing = UnpackNormal(surface.y);
			// A surface that the camera sees at an angle covers more than its texel shows
			float stretch = rsqrt(max(dot(facing, view), 0.25));
			float angle = radius * stretch * inverse;  // Radius of the disc as seen from the surface, for small angles
			// The visible surface is the front of an object, so the disc lies behind it
			if (dot(facing, direction) < 0.5)
				direction = normalize(direction - facing * angle / max(1.0 - 0.5 * angle * angle, 1e-3));
			else
				angle *= lerp(1.0, stretch, 0.5);
			hit = dot(direction, toLight) > max(1.0 - 0.5 * angle * angle, 0.0);
			// The surface in this pixel may be far from the sample
			reach = length(offset);
			left = length(offset - toLight * range);
		}
		// They also fade over the second half of the distance and next to the light's own model, so that they have no edge there
		float counts = (1.0 - edge * edge) * saturate(2.0 - 2.0 * reach / Distance) * saturate(left / fixture - 1.0);
		blocked = hit ? max(blocked, counts) : blocked;
	}
	return 1.0 - blocked;
}

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= OutputSize))
		return;
	LoadCamera();
	uint2 surface = Surfaces[id];
	float viewZ = asfloat(surface.x);

	Choice choice = { uint2(NO_LIGHT, NO_LIGHT), float3(0.0, 0.0, 0.0) };
	float2 visibility = 1.0;
	LightLimitFix::LightGrid cluster = (LightLimitFix::LightGrid)0;
	uint clusterIndex = 0;
	if (viewZ < MAX_DISTANCE && LightLimitFix::GetClusterIndex((float2(GetPixel(id)) + 0.5) / GetRenderSize(), viewZ, clusterIndex))
		cluster = LightLimitFix::lightGrid[clusterIndex];
	[branch] if (cluster.lightCount > 0)
	{
		float3 position = GetPosition(id, viewZ), normal = UnpackNormal(surface.y);
		choice = ChooseLights(cluster, position, normal);
		// Off the surface by the size of a pixel
		float3 origin = position + normal * (0.707 * length(Across) / GetRenderSize().x * viewZ);
		// A 4x4 pattern in which each row, column and quarter covers the range evenly
		static const uint SHIFTS[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
		float shift = (float(SHIFTS[(id.y & 3) * 4 + (id.x & 3)]) + 0.5) / 16.0;
		[branch] if (choice.Lights.x != NO_LIGHT)
			visibility.x = Trace(origin, normal, viewZ, ContactLights[choice.Lights.x], shift);
		[branch] if (choice.Lights.y != NO_LIGHT)
			visibility.y = Trace(origin, normal, viewZ, ContactLights[choice.Lights.y], shift);
		// A light drops out of the choice when a third one becomes brighter, so its shadow fades before that.
		static const float MARGIN = 0.1;
		float2 shown = saturate((choice.Weights.xy - choice.Weights.z) / max(MARGIN * choice.Weights.xy, 1e-9));
		visibility = lerp(1.0, visibility, shown * saturate((MAX_DISTANCE - viewZ) / (MAX_DISTANCE - FADE_START)) * Strength);
	}
	Output[id] = Pack(choice.Lights.x, visibility.x) | Pack(choice.Lights.y, visibility.y) << 16;
}
#endif
