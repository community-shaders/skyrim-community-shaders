#ifndef __RTGI_REFLECTION_RAYS_HLSLI__
#define __RTGI_REFLECTION_RAYS_HLSLI__

#include "Common/ColorManagement.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/Shading.hlsli"
#include "RTGI/Reflections.hlsli"
#include "RTGI/Screen.hlsli"

// Reflections that are sharper than the probes can show: those of water, with WATER defined, and else those of smooth
// surfaces in the G-buffer. All rays are those of a perfect mirror without waves, and with the normal map only as far as it
// turns whole areas. There is one per area of 4x4 pixels, or two where these show two surfaces, so that together they show a
// clean image. For surfaces, BlurReflectionsCS then spreads it by the roughness and keeps a history, and
// UpscaleReflectionsCS moves the result with the normal map or the waves. SelectReflectionsCS lists the areas with such
// surfaces, and nothing runs elsewhere. ReflectionDepthCS prepares the depth, and FollowReflectionsCS follows the rays over
// the screen. Where they leave it or pass behind something, TraceReflectionsCS follows one ray per tile of 8x8 pixels into
// the scene of the probes, and FillReflectionsCS hands its light to the areas
namespace RTGI
{
	static const uint REFLECTION_TILE = 8;        // Pixels per side of what the passes per pixel cover with a group
	static const uint REFLECTION_AREA = 4;        // The same for what shares a ray. Mirrors kReflectionArea
	static const uint REFLECTION_LAYERS = 2;      // Surfaces per area that have a ray of their own. Mirrors kReflectionLayers
	static const uint REFLECTION_DEPTH_MIPS = 4;  // Of 2x2 up to 16x16 pixels. Mirrors kReflectionDepthMips
	static const float NO_REFLECTION = -1.0;      // In the samples, whose alpha is else what SampleAlpha() returns
	static const float MAX_REFLECTED_LIGHT = 60000.0;

	Texture2D<float4> ColorTexture : register(t15);  // The scene without water
#if defined(WATER)
	static const float REFLECTION_RAY_START = 0.5;  // Distance of the rays' origin from the surface, in units
	Texture2D<float4> WaterMask : register(t16);    // z > 0 for water, whose normal is in xy. SceneDepthTexture then contains its depth
#else
	static const float REFLECTION_RAY_START = 3.0;
	Texture2D<float3> ReflectanceTexture : register(t16);
	// Per area and layer, see PackPick. 0 without a ray. FollowReflectionsCS reads what SelectReflectionsCS made, and smooths the normals for all after it
	Texture2D<uint> ReflectionPixels : register(t42);
#endif

	// Made by SelectReflectionsCS: the areas, the tiles and the pixels with a ray, each with room for all of the screen. x, and y in the upper half
	StructuredBuffer<uint> ReflectionAreas : register(t44);
	static const uint MOST_AREA_RAYS = REFLECTION_LAYERS;  // Mirrors RTGI.cpp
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
		uint packed = ReflectionAreas[index];
		area = uint2(packed & 0xFFFF, packed >> 16);
		return index < AreaArguments[PER_AREA + 3];
	}

	bool ListedTile(uint index, out uint2 tile)
	{
		uint length, stride;
		ReflectionAreas.GetDimensions(length, stride);
		uint packed = ReflectionAreas[TileList(length) + index];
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
		ReflectionAreas.GetDimensions(length, stride);
		UnpackRay(ReflectionAreas[RayList(length) + index], pixel, layer);
		return index < AreaArguments[PER_RAY + 3];
	}

	// A pixel that rays reflect. position is relative to the camera
	struct Reflector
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

	// Which of several places a ray is from in this frame. The blur and the history of surfaces average them. Water has neither and would
	// flicker, so its rays stay where they are
	uint TurnOfFrame(uint places)
	{
#if defined(WATER)
		return 0;
#else
		return SharedData::FrameCount % max(places, 1);
#endif
	}

	// A pixel of an area by its place there, along the rows
	uint2 PixelOf(uint index)
	{
		return uint2(index % REFLECTION_AREA, index / REFLECTION_AREA);
	}

	// Where a place on screen, in pixels, is on the grid of the areas. Their middles are at whole numbers
	float2 PlaceInAreas(float2 at)
	{
		return (at - 0.5) / float(REFLECTION_AREA) - 0.5;
	}

#if defined(WATER)
	uint2 SampleTexel(uint2 pixel, uint layer)
	{
		return pixel / REFLECTION_AREA;
	}
#else
	// Where the textures with one texel per area have the one of a layer: beside each other
	uint2 LayerTexel(uint2 area, uint layer)
	{
		return uint2(area.x + layer * ((Dimensions.x + REFLECTION_AREA - 1) / REFLECTION_AREA), area.y);
	}

	uint2 SampleTexel(uint2 pixel, uint layer)
	{
		return LayerTexel(pixel / REFLECTION_AREA, layer);
	}

	// What ReflectionPixels contains for an area and layer: which pixel has the ray, and the normal of the reflector
	uint PackPick(uint index, float3 normal)
	{
		uint2 packed = uint2(saturate(OctEncode(normal) * 0.5 + 0.5) * 4095.0 + 0.5);
		return (index + 1) | packed.x << 8 | packed.y << 20;
	}

	float3 PickNormal(uint packed)
	{
		return OctDecode(float2(packed >> 8 & 0xFFF, packed >> 20) / 4095.0 * 2.0 - 1.0);
	}

	// False without a ray
	bool UnpackPick(uint packed, uint2 area, out uint2 pixel, out float3 normal)
	{
		pixel = area * REFLECTION_AREA + PixelOf((packed & 0xFF) - 1);
		normal = PickNormal(packed);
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
	bool LoadReflector(uint2 pixel, out Reflector reflector)
	{
#if defined(WATER)
		float3 water = WaterMask[InputTexel(WaterMask, pixel)].xyz;
		reflector.position = ScreenPosition(pixel, SceneDepthTexture[pixel]);
		reflector.normal = GBuffer::DecodeNormal(water.xy);
		reflector.roughness = RoughnessAt(pixel);
		reflector.share = water.z > 0.0 && reflector.normal.z > -0.01 ? 1.0 : 0.0;
#else
		reflector.roughness = RoughnessAt(pixel);
		reflector.share = any(ReflectanceTexture[pixel] > 0.0) ? RayShare(reflector.roughness) : 0.0;
		if (!LoadSurface(pixel, reflector.position, reflector.normal))
			reflector.share = 0.0;
#endif
		return reflector.share > 0.0;
	}

	// The plane of the surface that rays start from. normal is that of the reflector. At an edge or on something thin, the depth beside a pixel is
	// that of something else, and the first person model has none that is of use. There normal takes its place. It can be far from that of a flat
	// surface, as on a wall with the normal of a puddle
	float3 ReflectorFace(uint2 pixel, Reflector reflector, float3 normal)
	{
#if !defined(WATER)
		static const float LEAST_ALIKE = 0.5;  // Cosine
		[branch] if (!IsFirstPerson(pixel))
		{
			bool flat;
			float3 face = FaceNormal(pixel, reflector.position, flat);
			normal = flat || dot(face, normal) >= LEAST_ALIKE ? face : normal;
		}
#endif
		return normal;
	}

	// The normal about which the ray of a pixel is reflected: for water its own, else that of the area and layer
	float3 ReflectorNormal(uint2 pixel, uint layer, Reflector reflector)
	{
#if defined(WATER)
		return reflector.normal;
#else
		return PickNormal(ReflectionPixels[SampleTexel(pixel, layer)]);
#endif
	}

	// A normal map can point the reflection into its own surface. The ray then leaves along the surface
	float3 LeaveFace(float3 direction, float3 face)
	{
		static const float LOWEST = 0.02;
		return normalize(direction + max(LOWEST - dot(direction, face), 0.0) * face);
	}

	// Share of a reflection that shows the surface itself, because a normal points it into there: that of a puddle on a wall or a kerb, for
	// example. A ray would leave along the surface and find the sky, where there is only the surface. slight and deep are sines of the angle
	// below the surface
	float ShowsItself(Reflector reflector, float3 normal, float3 face, float slight, float deep)
	{
		return smoothstep(slight, deep, -dot(reflect(normalize(reflector.position), normal), face));
	}

	// As LayerTexel, but for one texel per tile. The areas of a tile share the ray that follows into the scene what their own do not find on screen
	uint2 TracedTexel(uint2 tile, uint layer)
	{
		return uint2(tile.x + layer * ((Dimensions.x + REFLECTION_TILE - 1) / REFLECTION_TILE), tile.y);
	}

	// What FollowReflectionsCS leaves to the scene: which pixel of the area had the ray, the share that the screen has shown, and up to where the
	// ray hits nothing
	uint2 PackRest(uint2 pixel, float share, float start)
	{
		uint2 at = pixel % REFLECTION_AREA;
		return uint2(at.y * REFLECTION_AREA + at.x | uint(saturate(share) * 65535.0 + 0.5) << 16, asuint(start));
	}

	float RestShare(uint2 rest)
	{
		return float(rest.x >> 16) / 65535.0;
	}

#if !defined(WATER)
	// The middle of an area, in pixels
	float2 AreaMiddle(int2 area)
	{
		return float2(min(uint2(max(area, 0)) * REFLECTION_AREA + REFLECTION_AREA / 2, Dimensions - 1)) + 0.5;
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

	// Ray of a pixel. normal is that of the reflector, see ReflectorNormal, and face that of the surface, see ReflectorFace. origin is relative to the camera
	void ReflectionRay(Reflector reflector, float3 normal, float3 face, out float3 origin, out float3 direction)
	{
		direction = reflect(normalize(reflector.position), normal);
#if !defined(WATER)
		direction = LeaveFace(direction, face);
#endif
		origin = reflector.position + face * REFLECTION_RAY_START;
	}

	// Light of a ray that hits nothing, and in w its share. For water WaterCompositeCS adds that of the sky, from the game's cube map
	float4 MissedReflection(float3 direction)
	{
#if defined(WATER)
		return 0.0;
#else
		float3 light;
		[branch] if (HasSky())
			light = FilteredSky.SampleLevel(LinearClampSampler, direction, 0.0);
		else light = FarAmbient(direction, true);
		return float4(light, 1.0);
#endif
	}

#if !defined(WATER)
	// Share of the probes' light that what is close to a surface leaves open, as in DeferredCompositeCS.hlsl. Rays need none
	float3 OpenShare(uint2 pixel, Reflector reflector, float3 normal)
	{
		float4 occlusion = OcclusionTexture[pixel];
		float3 open = 1.0;
		if (LightFromBehind(pixel) > 0.0)
			occlusion.w = lerp(1.0, occlusion.w, LEAF_OCCLUSION);
		[branch] if (occlusion.w < 1.0)
		{
			float3 view = -normalize(reflector.position);
			open = MultiBounceAO(saturate(ReflectanceTexture[pixel]), LobeVisibility(normalize(occlusion.xyz * 2.0 - 1.0), occlusion.w, normal, LobeDirection(normal, view, reflector.roughness), reflector.roughness));
		}
		return open;
	}
#endif

	// Falls from 1 to 0 as a place, in pixels, leaves the screen. What the edge shows would be smeared further out
	float InsideScreen(float2 at)
	{
		static const float FADE = 32.0;
		float2 outside = max(max(-at, at - float2(Dimensions)), 0.0);
		return saturate(1.0 - max(outside.x, outside.y) / FADE);
	}

	// Keeps the light within half floats. Invalid light becomes black, or the pixels around it would take it over
	float3 LimitLight(float3 light)
	{
		return min(max(light, 0.0), MAX_REFLECTED_LIGHT);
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

#endif  // __RTGI_REFLECTION_RAYS_HLSLI__
