#ifndef __RTGI_MIRROR_RAYS_HLSLI__
#define __RTGI_MIRROR_RAYS_HLSLI__

#include "Common/ColorManagement.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/Shading.hlsli"
#include "RTGI/Reflections.hlsli"
#include "RTGI/Screen.hlsli"

// Reflections that are sharper than the probes can show: those of water, with WATER defined, and else those of smooth surfaces
// in the G-buffer. All rays are those of a perfect mirror without waves or a normal map, one per area of 4x4 pixels, so that together they
// show a clean image. For surfaces, BlurMirrorsCS then spreads it by the roughness and keeps a history, and UpscaleMirrorsCS
// moves the result with the normal map or the waves. SelectMirrorsCS lists the areas with such surfaces, and nothing runs
// elsewhere. MirrorDepthCS prepares the depth, and FollowMirrorsCS follows the rays over the screen. Those that leave it or pass
// behind something get the light of the probes
namespace RTGI
{
	static const uint MIRROR_TILE = 8;        // Pixels per side of what the passes per pixel cover with a group
	static const uint MIRROR_AREA = 4;        // The same for what shares a ray. Mirrors kMirrorArea
	static const uint MIRROR_LAYERS = 2;      // Surfaces per area that have a ray of their own. Mirrors kMirrorLayers
	static const uint MIRROR_DEPTH_MIPS = 5;  // Up to 16x16 pixels. Mirrors kMirrorDepthMips
	static const float NO_MIRROR = -1.0;      // In the samples, whose alpha is else what SampleAlpha() returns
	static const float MAX_MIRROR_LIGHT = 60000.0;

	Texture2D<float4> ColorTexture : register(t15);  // The scene without water
#if defined(WATER)
	static const float MIRROR_RAY_START = 0.5;    // Distance of the rays' origin from the surface, in units
	Texture2D<float4> WaterMask : register(t16);  // z > 0 for water, whose normal is in xy. SceneDepthTexture then contains its depth
#else
	static const float MIRROR_RAY_START = 3.0;
	Texture2D<float3> ReflectanceTexture : register(t16);
	Texture2D<unorm float4> OcclusionTexture : register(t17);  // Bent normal, and ambient visibility in w
#endif

	// Made by SelectMirrorsCS: the areas, the tiles and the pixels with a ray, each with room for all of the screen. x, and y in the upper half
	StructuredBuffer<uint> MirrorAreas : register(t44);
	static const uint MOST_AREA_RAYS = MIRROR_LAYERS;  // Mirrors RTGI.cpp
	Buffer<uint> AreaArguments : register(t45);
	// The dispatch arguments in there, four values each. The last of the four is the number of tiles, rays or areas. Mirrors RTGI.cpp
	static const uint PER_TILE = 0, PER_RAY = 4, PER_AREA = 8, PER_SCREEN = 12;
	// At 4K there can be more tiles than Direct3D 11 allows groups in a row, so those per tile form a rectangle
	static const uint TILE_GROUPS_X = 256;

	// Where the tiles start in the list, by its length
	uint TileList(uint length)
	{
		return length / (2 + MOST_AREA_RAYS);
	}

	uint RayList(uint length)
	{
		return TileList(length) * 2;
	}

	// False past the end of the list
	bool ListedArea(uint index, out uint2 area)
	{
		uint packed = MirrorAreas[index];
		area = uint2(packed & 0xFFFF, packed >> 16);
		return index < AreaArguments[PER_AREA + 3];
	}

	bool ListedTile(uint index, out uint2 tile)
	{
		uint length, stride;
		MirrorAreas.GetDimensions(length, stride);
		uint packed = MirrorAreas[TileList(length) + index];
		tile = uint2(packed & 0xFFFF, packed >> 16);
		return index < AreaArguments[PER_TILE + 3];
	}

	uint PackRay(uint2 pixel, uint layer)
	{
		return pixel.x | pixel.y << 16 | layer << 31;
	}

	void UnpackRay(uint packed, out uint2 pixel, out uint layer)
	{
		pixel = uint2(packed & 0xFFFF, packed >> 16 & 0x7FFF);
		layer = packed >> 31;
	}

	// The same for the pixels with a ray
	bool ListedRay(uint index, out uint2 pixel, out uint layer)
	{
		uint length, stride;
		MirrorAreas.GetDimensions(length, stride);
		UnpackRay(MirrorAreas[RayList(length) + index], pixel, layer);
		return index < AreaArguments[PER_RAY + 3];
	}

	// A pixel that rays reflect. position is relative to the camera
	struct Mirror
	{
		float3 position, normal;
		float roughness;
		float share;  // Of the reflection that the rays provide. The probes provide the rest
	};

	// The texel of an input that covers a pixel. The inputs may be smaller than the screen
	uint2 InputTexel(Texture2D<float4> input, uint2 pixel)
	{
		uint2 size;
		input.GetDimensions(size.x, size.y);
		return uint2((float2(pixel) + 0.5) * float2(size) * SharedData::BufferDim.zw);
	}

	bool IsWater(uint2 pixel)
	{
#if defined(WATER)
		return WaterMask[InputTexel(WaterMask, pixel)].z > 0.0;
#else
		return false;  // Not drawn yet
#endif
	}

#if defined(WATER)
	// The pixel of an area whose ray stands for it. All take turns, and those after each other are far apart. Without temporal
	// antialiasing it stays the same
	uint2 RayPixel(uint2 area)
	{
		uint turn = SharedData::FrameCount;
		uint2 at = uint2(turn & 1, (turn ^ turn >> 1) & 1) << 1 | uint2(turn >> 2 & 1, (turn >> 2 ^ turn >> 3) & 1);
		return min(area * MIRROR_AREA + at, Dimensions - 1);
	}

	uint2 SampleTexel(uint2 pixel, uint layer)
	{
		return pixel / MIRROR_AREA;
	}
#else
	// Where the textures with one texel per area have the one of a layer: beside each other
	uint2 LayerTexel(uint2 area, uint layer)
	{
		return uint2(area.x + layer * ((Dimensions.x + MIRROR_AREA - 1) / MIRROR_AREA), area.y);
	}

	uint2 SampleTexel(uint2 pixel, uint layer)
	{
		return LayerTexel(pixel / MIRROR_AREA, layer);
	}

	// What SelectMirrorsCS stores for an area and layer: which pixel has the ray, and roughly the normal of its surface
	uint PackPick(uint index, float3 face)
	{
		uint2 normal = uint2(saturate(OctEncode(face) * 0.5 + 0.5) * 4095.0 + 0.5);
		return (index + 1) | normal.x << 8 | normal.y << 20;
	}

	// False without a ray
	bool UnpackPick(uint packed, uint2 area, out uint2 pixel, out float3 face)
	{
		uint index = (packed & 0xFF) - 1;
		pixel = area * MIRROR_AREA + uint2(index % MIRROR_AREA, index / MIRROR_AREA);
		face = OctDecode(float2(packed >> 8 & 0xFFF, packed >> 20) / 4095.0 * 2.0 - 1.0);
		return packed != 0;
	}
#endif

	float RoughnessAt(uint2 pixel)
	{
#if defined(WATER)
		return 0.0;
#else
		return 1.0 - NormalRoughnessTexture[pixel].z;
#endif
	}

	// Alpha of a sample: for water the share of light from what the ray hit, for surfaces the distance of that
	float SampleAlpha(float share, float range)
	{
#if defined(WATER)
		return share;
#else
		return range;
#endif
	}

	// False without anything that rays reflect. From below, water has none: its normal then points down. That of vertical water
	// may be stored slightly downward
	bool LoadMirror(uint2 pixel, out Mirror mirror)
	{
#if defined(WATER)
		float3 water = WaterMask[InputTexel(WaterMask, pixel)].xyz;
		mirror.position = ScreenPosition(pixel, SceneDepthTexture[pixel]);
		mirror.normal = GBuffer::DecodeNormal(water.xy);
		mirror.roughness = RoughnessAt(pixel);
		mirror.share = water.z > 0.0 && mirror.normal.z > -0.01 ? 1.0 : 0.0;
#else
		mirror.roughness = RoughnessAt(pixel);
		mirror.share = any(ReflectanceTexture[pixel] > 0.0) ? RayShare(mirror.roughness) : 0.0;
		if (!LoadSurface(pixel, mirror.position, mirror.normal))
			mirror.share = 0.0;
#endif
		return mirror.share > 0.0;
	}

	// Normal of the geometry at a pixel, without the normal map, from the depth of its neighbours. On each axis the nearer one
	// is more likely to belong to the same surface
	float3 FaceNormal(uint2 pixel, float3 position)
	{
		float3 right = ScreenPosition(pixel + uint2(1, 0), SceneDepthTexture[pixel + uint2(1, 0)]) - position;
		float3 left = position - ScreenPosition(pixel - uint2(1, 0), SceneDepthTexture[pixel - uint2(1, 0)]);
		float3 down = ScreenPosition(pixel + uint2(0, 1), SceneDepthTexture[pixel + uint2(0, 1)]) - position;
		float3 up = position - ScreenPosition(pixel - uint2(0, 1), SceneDepthTexture[pixel - uint2(0, 1)]);
		float3 normal = normalize(cross(dot(right, right) < dot(left, left) ? right : left, dot(down, down) < dot(up, up) ? down : up));
		return dot(normal, position) > 0.0 ? -normal : normal;
	}

	// Just beyond the near plane is only the first person model. The game squeezes its depth, which leaves it flat
	bool IsFirstPerson(uint2 pixel)
	{
		static const float FIRST_PERSON_DEPTH = 18.0;  // Units. Mirrors DeferredCompositeCS.hlsl
		return SharedData::GetScreenDepth(SceneDepthTexture[pixel]) < FIRST_PERSON_DEPTH;
	}

	// Normal of the side of a surface from which its rays start
	float3 MirrorFace(uint2 pixel, Mirror mirror)
	{
#if defined(WATER)
		return mirror.normal;
#else
		return IsFirstPerson(pixel) ? mirror.normal : FaceNormal(pixel, mirror.position);
#endif
	}

	// A normal map can point the reflection into its own surface. The ray then leaves along the surface
	float3 LeaveFace(float3 direction, float3 face)
	{
		static const float LOWEST = 0.02;
		return normalize(direction + max(LOWEST - dot(direction, face), 0.0) * face);
	}

#if !defined(WATER)
	// The middle of an area, in pixels
	float2 AreaMiddle(int2 area)
	{
		return float2(min(uint2(max(area, 0)) * MIRROR_AREA + MIRROR_AREA / 2, Dimensions - 1)) + 0.5;
	}

	// Where a place on screen, in pixels, is on the grid of the areas. Their middles are at whole numbers
	float2 PlaceInAreas(float2 at)
	{
		return (at - 0.5) / float(MIRROR_AREA) - 0.5;
	}

	// Direction from the camera to the middle of an area
	float3 AreaDirection(int2 area)
	{
		return normalize(ScreenPosition(uint2(AreaMiddle(area)), 0.5));
	}

	// Distance from the camera to a plane. At its horizon, the distance of the point that describes it
	float PlaneDistance(float3 direction, float3 on, float3 face)
	{
		float known = length(on), found = dot(on, face) / min(dot(direction, face), -1e-4);
		return found > 0.5 * known && found < 2.0 * known ? found : known;
	}
#endif

	// Ray of a pixel. origin is relative to the camera
	void MirrorReflection(uint2 pixel, Mirror mirror, out float3 origin, out float3 direction)
	{
		float3 face = MirrorFace(pixel, mirror), view = -normalize(mirror.position);
		direction = reflect(-view, face);
#if !defined(WATER)
		direction = LeaveFace(direction, face);
#endif
		origin = mirror.position + face * MIRROR_RAY_START;
	}

	// Light of a ray that hits nothing, and in w its share. For water UpscaleMirrorsCS adds that of the sky, from the game's cube map.
	// roughness: how much the sky is filtered, 0 for what BlurMirrorsCS spreads
	float4 BeyondMirror(float3 direction, float roughness)
	{
#if defined(WATER)
		return 0.0;
#else
		float3 light;
		[branch] if (HasSky())
		{
			float4 sky = FilteredSky.SampleLevel(LinearClampSampler, direction, roughness * LAST_CUBE_MIP);
			light = sky.rgb * sky.w;
		}
		else light = FarAmbient(direction, true);
		return float4(light, 1.0);
#endif
	}

#if !defined(WATER)
	// Share of the probes' light that what is close to a surface leaves open, as in DeferredCompositeCS.hlsl. The rays over the screen need none
	float3 OpenShare(uint2 pixel, Mirror mirror, float3 normal)
	{
		float4 occlusion = OcclusionTexture[pixel];
		float3 open = 1.0;
		[branch] if (occlusion.w < 1.0 && !IsFirstPerson(pixel))
		{
			float3 view = -normalize(mirror.position);
			open = MultiBounceAO(saturate(ReflectanceTexture[pixel]), LobeVisibility(normalize(occlusion.xyz * 2.0 - 1.0), occlusion.w, normal, LobeDirection(normal, view, mirror.roughness), mirror.roughness));
		}
		return open;
	}
#endif

	// Light of the probes for a ray whose hit the screen does not show, and in w its share
	float4 BeyondReach(Mirror mirror, float3 direction)
	{
		// The rays ignore the normal map and the waves, so the normal is the one that turns the view into this direction
		float3 toward = normalize(mirror.position), middle = direction - toward, normal = dot(middle, middle) > 1e-6 ? normalize(middle) : mirror.normal;
#if defined(FINE_MAPS)
		// As sharp as possible, as the blur follows
		ReadsFine = true;
		mirror.roughness = 0.0;
#endif
		float4 light = ReflectProbes(mirror.position + FrameBuffer::CameraPosAdjust.xyz, normal, -toward, direction, mirror.roughness);
		float4 sky = light.w > 0.0 ? BeyondMirror(direction, mirror.roughness) : 0.0;
#if defined(FINE_MAPS)
		ReadsFine = false;
#endif
		return float4(light.rgb + light.w * sky.rgb, 1.0 - light.w + light.w * sky.w);
	}

	// Keeps the light within half floats. Invalid light becomes black, or the pixels around it would take it over
	float3 LimitLight(float3 light)
	{
		return min(max(light, 0.0), MAX_MIRROR_LIGHT);
	}

	// How surely a ray meets the side of a surface that the screen shows. Normal maps make this uncertain at shallow angles, so
	// slightly turned away still counts
	float ShownSide(uint2 pixel, float3 direction)
	{
		static const float MOST = 0.3, SURE = 0.0;
		float3 position, normal;
		LoadSurface(pixel, position, normal);
		return 1.0 - smoothstep(SURE, MOST, dot(normal, direction));
	}

	// Falls from 1 to 0 towards the edges of the screen, where what it shows gives way to what is known without it
	float ShareOnScreen(uint2 pixel)
	{
		static const float FADE = 0.3;  // Of half the screen
		float2 inside = 1.0 - abs((float2(pixel) + 0.5) / float2(Dimensions) * 2.0 - 1.0);
		float2 share = smoothstep(0.0, 1.0, saturate(inside / FADE));
		return share.x * share.y;
	}
}

#endif  // __RTGI_MIRROR_RAYS_HLSLI__
