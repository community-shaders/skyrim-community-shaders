// Contact shadows of local lights such as candles, campfires and forges, traced through the depth buffer from each surface
// towards the light for a limited distance. There is no noise and no history, so the result is stable and only depends on
// the current frame's depth.
//
// DOWNSCALE, the first pass, builds a pyramid of depth. The trace then runs once for each of three parts of the way.
// Parts farther from the surface are longer and are traced at a lower resolution with longer steps, so all parts cost
// about the same: half resolution next to the surface, an eighth at the far end. They run from the far end to the surface,
// and each multiplies its result with that of the next farther one.
//
// Every texel traces to the two lights that add most to its surface, found in the clusters of Light Limit Fix. The result
// holds each light's index with its visibility, so that a shadow only darkens the light that is blocked. All other lights
// keep their light.
//
// The output of FINEST, the part next to the surface, is read by ScreenSpaceShadows.hlsli (R32G32_UINT):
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
Texture2D<float2> DepthPyramid : register(t1);  // DOWNSCALE: the previous mip only
SamplerState LinearSampler : register(s0);

cbuffer LocalContactCB : register(b1)
{
	float2 FullSize;    // Screen size in pixels, before dynamic resolution
	float2 OutputSize;  // Half the render size
	float Strength;
	float Thickness;  // Assumed depth of objects, in units
	float Hardness;   // Light lost per unit of the way inside an object
	uint Part;        // Part of the way, 0 next to the surface. DOWNSCALE: mip to write
	float Distance;   // How far from a surface objects shadow it, in units
	float3 pad;
};

// Extent of a mip of the pyramid, and of a part's result, that is in use at the current render size.
float2 GetExtent(uint mip)
{
	return ceil(OutputSize / float(1u << mip));
}

float2 GetRenderSize()
{
	return FullSize * FrameBuffer::DynamicResolutionParams1.xy;
}

#if defined(DOWNSCALE)

RWTexture2D<float2> Output : register(u0);

// Writes the mean of the depth and of its square. Together they tell how much of a texel's area lies in front of a point
// on a ray, which a filtered depth alone does not. The filter is a Gaussian of 0.84 source texels and covers 4x4 of them:
// with a plain mean of 2x2, the texels of the low resolutions show as steps in the shadows.
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= GetExtent(Part)))
		return;
	float2 moments = 0.0;
#	if defined(FROM_DEPTH)
	static const float WEIGHTS[4] = { 0.0975, 0.4025, 0.4025, 0.0975 };
	int2 last = int2(GetRenderSize()) - 1;
	[unroll] for (uint i = 0; i < 16; i++)
	{
		int2 offset = int2(i & 3, i >> 2);
		float viewZ = SharedData::GetScreenDepth(DepthTexture.Load(int3(clamp(int2(id) * 2 - 1 + offset, 0, last), 0)));
		moments += WEIGHTS[offset.x] * WEIGHTS[offset.y] * float2(viewZ, viewZ * viewZ);
	}
#	else
	// The same weights, from four samples between the texels.
	float2 size;
	DepthPyramid.GetDimensions(size.x, size.y);
	float2 last = GetExtent(Part - 1) - 0.5;
	[unroll] for (uint i = 0; i < 4; i++)
	{
		float2 offset = float2(i & 1, i >> 1) * 1.39 - 0.695;
		moments += 0.25 * DepthPyramid.SampleLevel(LinearSampler, clamp(float2(id) * 2.0 + 1.0 + offset, 0.5, last) / size, 0);
	}
#	endif
	Output[id] = moments;
}

#else

#	if defined(FINEST)
RWTexture2D<uint2> Output : register(u0);
#	else
RWTexture2D<uint> Output : register(u0);  // Visibility of two lights, see Pack
#	endif
Texture2D<uint> FartherPart : register(t2);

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

static const float MAX_DISTANCE = 4096.0;  // View depth beyond which the shadows are too small to see. Mirrors ScreenSpaceShadows::CONTACT_MAX_DISTANCE
static const float FADE_START = 3072.0;
static const uint LAST_PART = 2;
static const float PART_ENDS[LAST_PART + 1] = { 0.01, 0.09, 0.73 };  // In widths of the screen. Only close to the camera is Distance longer
static const float FIRST_STEP = 1.28;                                // Of part 0, in pixels. Doubles with each part, as the texels of the pyramid do

static const uint NO_LIGHT = 1023;  // Mirrors LightLimitFix::NO_CONTACT_LIGHT

// One light of a part's result: its index in 10 bits and its visibility in 6. A texel holds two.
uint Pack(uint light, float visibility)
{
	return light << 6 | uint(round(visibility * 63.0));
}

// The pixel whose surface a texel of a part stands for.
int2 GetPixel(int2 id, uint part)
{
	return min(id * int(2u << part) + int(1u << part), int2(GetRenderSize()) - 1);
}

float3 GetPosition(int2 pixel, float depth, out float4 homogeneous)
{
	float2 uv = (float2(pixel) + 0.5) / GetRenderSize();
	homogeneous = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
	return homogeneous.xyz / homogeneous.w;
}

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

// Visibility of the two lights along the farther parts of the way, from the four nearest texels of the next part that
// lie on the same surface and traced to the same light.
float2 GetFartherParts(int2 id, uint2 lights, float3 position, float3 normal, float viewZ)
{
	float2 at = (float2(id) - 0.5) * 0.5;
	int2 base = int2(floor(at));
	float2 f = at - float2(base);
	int2 last = int2(GetExtent(Part + 1)) - 1;
	float2 sum = 0.0;
	float2 weight = 0.0;
	[unroll] for (uint i = 0; i < 4; i++)
	{
		int2 offset = int2(i & 1, i >> 1);
		int2 texel = clamp(base + offset, 0, last);
		int2 pixel = GetPixel(texel, Part + 1);
		float4 homogeneous;
		float distanceToPlane = abs(dot(GetPosition(pixel, DepthTexture.Load(int3(pixel, 0)), homogeneous) - position, normal));
		uint2 packed = uint2(FartherPart[texel] & 0xFFFF, FartherPart[texel] >> 16);
		uint2 packedLights = packed >> 6;
		float2 visibility = float2(packed & 63) / 63.0;
		float w = (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y) * saturate(2.0 - distanceToPlane / (0.004 * viewZ)) + 1e-5;
		[unroll] for (uint j = 0; j < 2; j++)
		{
			bool2 same = packedLights == lights[j];
			sum[j] += w * (same.x ? visibility.x : same.y ? visibility.y :
															0.0);
			weight[j] += any(same) ? w : 0.0;
		}
	}
	return weight > 0.0 ? sum / max(weight, 1e-6) : 1.0;
}

// How much of the light gets through this part of the way.
float Trace(float3 origin, ContactLight light)
{
	float3 toLight = light.Position - origin;
	float range = length(toLight);
	// The candlestick, logs or lantern of a light would block it in all directions, so what is this close to it does not count.
	float fixture = clamp(0.0625 / light.InvRadius, 16.0, 32.0);

	float4 start = mul(FrameBuffer::CameraViewProj, float4(origin, 1.0));
	float4 way = mul(FrameBuffer::CameraViewProj, float4(toLight, 0.0));
	// To a light behind the camera, only the way up to the near plane is on the screen.
	float whole = min(start.w + way.w > SharedData::CameraData.y ? 1.0 : saturate((SharedData::CameraData.y - start.w) / way.w), Distance / max(range, 1e-2));
	float4 end = start + way * whole;
	range *= whole;
	float beyond = length(toLight) - range;

	float2 from = float2(start.x, -start.y) / start.w * 0.5 + 0.5;
	float2 across = float2(end.x, -end.y) / end.w * 0.5 + 0.5 - from;
	across = abs(across) < 1e-6 ? 1e-6 : across;
	float2 exits = ((across > 0.0 ? 1.0 : 0.0) - from) / across;  // Where the ray leaves the screen
	float2 size = GetRenderSize();
	float widths = length(across * float2(1.0, size.y / size.x));

	// All in fractions of the way across the screen.
	float begin = Part > 0 ? PART_ENDS[Part - 1] / widths : 0.0;
	float finish = min(min(PART_ENDS[Part] / widths, 1.0), min(exits.x, exits.y));
	float stepLength = FIRST_STEP * float(1u << Part) / (size.x * widths);
	uint steps = begin < finish ? uint(ceil((finish - begin) / stepLength)) : 0;

	float2 pyramidSize;
	DepthPyramid.GetDimensions(pyramidSize.x, pyramidSize.y);
	float2 toPyramid = size * 0.5 / pyramidSize;
	// Depth along the ray is linear in its inverse, and the distance travelled follows from it.
	float before = begin * start.w / lerp(end.w, start.w, begin);
	float inside = 0.0;  // Length of the way inside objects
	float through = 1.0, lost = 0.0;
	[loop] for (uint i = 1; i <= steps && through > 0.007; i++)
	{
		float across01 = min(begin + float(i) * stepLength, finish);
		float viewZ = start.w * end.w / lerp(end.w, start.w, across01);
		float travelled = across01 * viewZ / end.w;
		float segment = (travelled - before) * range;
		before = travelled;

		// The next lower resolution blends in along the part, so that no edge shows where the next part begins.
		float mip = max(float(Part) - 1.0 + float(i) / float(steps), 0.0);
		float2 uv = from + across * across01;
		float2 moments = DepthPyramid.SampleLevel(LinearSampler, uv * toPyramid, mip);
		float variance = max(moments.y - moments.x * moments.x, 3e-7 * moments.x * moments.x);  // At least the rounding error
		// Chebyshev's inequality bounds how much of the area is in front of the ray, less what is so far in front that the
		// ray has left the object at its back. Steps longer than the object is thick would jump over it, and far away the
		// smallest variance is that of a thin object.
		float behind = moments.x > viewZ ? 0.0 : viewZ - moments.x;
		float past = viewZ - moments.x - max(Thickness, max(segment, 0.004 * viewZ));
		float covered = saturate(behind * behind / (variance + behind * behind) - (past > 0.0 ? 1.0 : variance / (variance + past * past)));
		// Shadows fade out toward the edge of the screen, where the objects that cast them disappear.
		float2 border = saturate(1.0 - 5.0 * min(uv, 1.0 - uv));
		float edge = max(border.x, border.y);
		float open = saturate((range * (1.0 - travelled) + beyond) / fixture - 1.0);
		// Objects count less in the second half of the distance, so that shadows have no edge where it ends.
		open *= saturate(2.0 - 2.0 * range * travelled / Distance);
		inside += covered * open * segment;
		float next = exp(-Hardness * inside);
		lost += (through - next) * (1.0 - edge * edge);
		through = next;
	}
	return 1.0 - lost;
}

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(float2(id) >= GetExtent(Part)))
		return;
	int2 pixel = GetPixel(id, Part);
	float depth = DepthTexture.Load(int3(pixel, 0));
	float viewZ = SharedData::GetScreenDepth(depth);

	Choice choice = { uint2(NO_LIGHT, NO_LIGHT), float3(0.0, 0.0, 0.0) };
	float2 visibility = 1.0;
	LightLimitFix::LightGrid cluster = (LightLimitFix::LightGrid)0;
	uint clusterIndex = 0;
	if (viewZ < MAX_DISTANCE && LightLimitFix::GetClusterIndex((float2(pixel) + 0.5) / GetRenderSize(), viewZ, clusterIndex))
		cluster = LightLimitFix::lightGrid[clusterIndex];
	[branch] if (cluster.lightCount > 0)
	{
		float4 homogeneous;
		float3 position = GetPosition(pixel, depth, homogeneous);
		float3 normal = GetNormal(pixel, depth, homogeneous, position);
		choice = ChooseLights(cluster, position, normal);
		[branch] if (choice.Weights.x > 0.0)
		{
#	if !defined(FARTHEST)
			visibility = GetFartherParts(id, choice.Lights, position, normal, viewZ);
#	endif
			float3 origin = position + normal * max(0.5, 0.002 * viewZ);  // off the surface, scaled with depth error
			[loop] for (uint i = 0; i < 2; i++)
			{
				uint light = i ? choice.Lights.y : choice.Lights.x;
				float through = i ? visibility.y : visibility.x;
				[branch] if (light != NO_LIGHT && through > 0.0)
					through *= Trace(origin, ContactLights[light]);
				visibility = i ? float2(visibility.x, through) : float2(through, visibility.y);
			}
		}
	}

#	if defined(FINEST)
	// A light drops out of the choice when a third one becomes brighter, so its shadow fades before that.
	static const float MARGIN = 0.1;
	float2 shown = saturate((choice.Weights.xy - choice.Weights.z) / max(MARGIN * choice.Weights.xy, 1e-9));
	shown *= saturate((MAX_DISTANCE - viewZ) / (MAX_DISTANCE - FADE_START)) * Strength;
	uint2 stored = uint2(round(saturate(lerp(1.0, visibility, shown)) * 255.0));
	Output[id] = uint2(choice.Lights.x | choice.Lights.y << 10, f32tof16(min(viewZ, 60000.0)) | stored.x << 16 | stored.y << 24);
#	else
	Output[id] = Pack(choice.Lights.x, visibility.x) | Pack(choice.Lights.y, visibility.y) << 16;
#	endif
}
#endif
