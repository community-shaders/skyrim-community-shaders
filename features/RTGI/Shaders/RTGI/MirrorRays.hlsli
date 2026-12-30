#ifndef __RTGI_MIRROR_RAYS_HLSLI__
#define __RTGI_MIRROR_RAYS_HLSLI__

#include "Common/ColorManagement.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "RTGI/Reflections.hlsli"
#include "RTGI/Screen.hlsli"

// Reflections that are sharper than the probes can show: those of water, with WATER defined, and else those of smooth surfaces
// in the G-buffer. Rays treat water as flat, and UpscaleMirrorsCS moves the result with the waves. One pixel of every other
// block of 2x2 has a ray per frame, on water one of every block of 4x4, or on rougher surfaces one of every area of 8x8.
// SelectMirrorsCS lists the areas with such surfaces, and nothing runs elsewhere. MirrorDepthCS prepares the depth,
// TraceMirrorsCS follows the rays over the screen, ShadeMirrorsCS traces those that leave it or pass behind something,
// BlurMirrorsCS spreads those of rougher surfaces over their lobe, and UpscaleMirrorsCS fills in all pixels
namespace RTGI
{
#if defined(WATER)
	static const uint MIRROR_BLOCK = 4;
#else
	static const uint MIRROR_BLOCK = 2;
#endif
	static const uint MIRROR_AREA = 8;        // Mirrors kMirrorArea
	static const uint MIRROR_DEPTH_MIPS = 5;  // Up to 16x16 pixels. Mirrors kMirrorDepthMips
	static const float NO_MIRROR = -1.0;      // In the samples, whose alpha is else what SampleAlpha() returns
	static const float MAX_MIRROR_LIGHT = 60000.0;

	Texture2D<float4> ColorTexture : register(t15);  // The scene without water
#if defined(WATER)
	static const float MIRROR_RAY_START = 0.5;    // Distance of the rays' origin from the surface, in units
	Texture2D<float4> WaterMask : register(t16);  // z > 0 for water, whose normal is in xy. SceneDepthTexture then contains its depth
#else
	// Objects are drawn in full detail but traced as simplified meshes, which may lie this far outside
	static const float MIRROR_RAY_START = 3.0;
	Texture2D<float3> ReflectanceTexture : register(t16);
#endif

	struct MirrorRay
	{
		float3 dynamicPosition;  // Hit on a dynamic object
		uint pixel;
		uint normal;  // Octahedral, facing the ray's origin. NOTHING without a hit on a dynamic object
		uint albedo;  // Encoded like the samples' colours
		uint2 glow;   // Three half floats, then the room
		float start;  // The ray is known to hit nothing before
	};
	static const uint NOTHING = 0xFFFFFFFF;

	// Made by SelectMirrorsCS: the areas, and after room for all of the screen the pixels with a ray. x, and y in the upper half
	StructuredBuffer<uint> MirrorAreas : register(t44);
	static const uint MOST_AREA_RAYS = 8;  // Mirrors RTGI.cpp
	Buffer<uint> AreaArguments : register(t45);
	// The dispatch arguments in there, four values each. The last of the four is the number of
	// areas for PER_AREA, and that of rays for PER_RAY. Mirrors RTGI.cpp
	static const uint PER_AREA = 0, PER_RAY = 4, PER_BLUR = 8, PER_SCREEN = 12;
	// At 4K there can be more areas than Direct3D 11 allows groups in a row, so those per area form a rectangle
	static const uint AREA_GROUPS_X = 256;

	// False past the end of the list
	bool ListedArea(uint index, out uint2 area)
	{
		uint packed = MirrorAreas[index];
		area = uint2(packed & 0xFFFF, packed >> 16);
		return index < AreaArguments[PER_AREA + 3];
	}

	// Where the rays start in the list, by its length
	uint RayList(uint length)
	{
		return length / (1 + MOST_AREA_RAYS);
	}

	// The same for the pixels with a ray
	bool ListedRay(uint index, out uint2 pixel)
	{
		uint length, stride;
		MirrorAreas.GetDimensions(length, stride);
		uint packed = MirrorAreas[RayList(length) + index];
		pixel = uint2(packed & 0xFFFF, packed >> 16);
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

	// Blocks with a ray in this frame form a checkerboard, or are all of them on water. Without temporal antialiasing it stays
	// the same
	bool HasRay(uint2 block)
	{
#if defined(WATER)
		return true;
#else
		return ((block.x + block.y + SharedData::FrameCount) & 1) == 0;
#endif
	}

	// The pixel of a block whose ray stands for it. All take turns
	uint2 RayPixel(uint2 block)
	{
		uint turn = SharedData::FrameCount;
#if defined(WATER)
		// Each quarter of a block once in four frames, diagonal ones after each other
		uint2 at = uint2((turn & 1) << 1 | (turn >> 2 & 1), ((turn ^ turn >> 1) & 1) << 1 | ((turn >> 2 ^ turn >> 3) & 1));
#else
		uint2 at = uint2(turn >> 1 & 1, turn >> 2 & 1);
#endif
		return min(block * MIRROR_BLOCK + at, Dimensions - 1);
	}

	float RoughnessAt(uint2 pixel)
	{
#if defined(WATER)
		return 0.0;
#else
		return 1.0 - NormalRoughnessTexture[pixel].z;
#endif
	}

	// Whether a surface has one ray per area. These rays ignore the normal map and point to the middle of the lobe, so that
	// together they show a clean image. The blur then replaces rays in random directions, and UpscaleMirrorsCS distorts the
	// image by the normal map
	bool IsCoarse(float roughness)
	{
#if defined(WATER)
		return false;
#else
		static const float SMOOTHEST = 0.1;
		return roughness >= SMOOTHEST;
#endif
	}

	// The block of an area that has its ray in this frame. All eight that have one at all take turns
	uint2 AreaBlock(uint2 area)
	{
		static const uint BLOCKS = MIRROR_AREA / MIRROR_BLOCK;
		uint turn = (SharedData::FrameCount * 5 + Hash(area.x + area.y * Dimensions.x)) & 7, y = turn & 3;
		return area * BLOCKS + uint2((turn >> 2) * 2 + ((y + SharedData::FrameCount) & 1), y);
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

	// Reflects about a normal sampled from the lobe. Uses Gaussian slopes, as GGX's long tail would only add noise. Without
	// temporal antialiasing the noise would stay, so the reflection is then a sharp one
	float3 PickReflection(uint2 pixel, float3 normal, float3 view, float roughness)
	{
		static const float MIRROR_ALPHA = 1e-4;  // Treated as a perfect mirror below this
		float3 around = normal;
		float spread = roughness * roughness;
		if (spread > MIRROR_ALPHA && SharedData::FrameCount) {
			float2 seed = float2(Random::InterleavedGradientNoise(float2(pixel)), HashFloat(pixel.x + pixel.y * Dimensions.x));
			float2 random = Random::R2Sequence(SharedData::FrameCount % 64, seed);
			float slope = spread * sqrt(-log(1.0 - 0.98 * random.x)), sine, cosine;
			sincos(Math::TAU * random.y, sine, cosine);
			float3 across, along;
			Basis(normal, across, along);
			around = normalize(normal + slope * (cosine * across + sine * along));
		}
		return reflect(-view, around);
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

	// Normal of the side of a surface from which its rays start
	float3 MirrorFace(uint2 pixel, Mirror mirror)
	{
#if defined(WATER)
		return mirror.normal;
#else
		// Just beyond the near plane is only the first person model. The game squeezes its depth, which leaves it flat
		static const float FIRST_PERSON_DEPTH = 18.0;  // Units. Mirrors DeferredCompositeCS.hlsl
		return SharedData::GetScreenDepth(SceneDepthTexture[pixel]) < FIRST_PERSON_DEPTH ? mirror.normal : FaceNormal(pixel, mirror.position);
#endif
	}

	// A normal map can point the reflection into its own surface. The ray then leaves along the surface
	float3 LeaveFace(float3 direction, float3 face)
	{
		static const float LOWEST = 0.02;
		return normalize(direction + max(LOWEST - dot(direction, face), 0.0) * face);
	}

	// Ray of a pixel. origin is relative to the camera
	void MirrorReflection(uint2 pixel, Mirror mirror, out float3 origin, out float3 direction)
	{
		float3 face = MirrorFace(pixel, mirror), view = -normalize(mirror.position);
#if defined(WATER)
		direction = reflect(-view, face);
#else
		direction = LeaveFace(IsCoarse(mirror.roughness) ? LobeDirection(face, view, mirror.roughness) : PickReflection(pixel, mirror.normal, view, mirror.roughness), face);
#endif
		origin = mirror.position + face * MIRROR_RAY_START;
	}

	// Light of a ray that hits nothing, and in w its share. For water UpscaleMirrorsCS adds that of the sky, from the game's cube map
	float4 BeyondMirror(Mirror mirror, float3 direction)
	{
#if defined(WATER)
		return 0.0;
#else
		float3 light;
		[branch] if (HasSky())
		{
			float4 sky = FilteredSky.SampleLevel(LinearClampSampler, direction, mirror.roughness * LAST_CUBE_MIP);
			light = sky.rgb * sky.w;
		}
		else light = FarAmbient(direction, true);
		return float4(light, 1.0);
#endif
	}

	// Light of a ray that has hit nothing within its length, and in w its share, from the probes
	float4 BeyondReach(Mirror mirror, float3 direction, float reach)
	{
		float4 light = ReflectProbes(mirror.position + FrameBuffer::CameraPosAdjust.xyz, mirror.normal, -normalize(mirror.position), direction, 0.0, reach);
		float4 sky = light.w > 0.0 ? BeyondMirror(mirror, direction) : 0.0;
		return float4(light.rgb + light.w * sky.rgb, 1.0 - light.w + light.w * sky.w);
	}

	// Keeps the light within half floats. Invalid light becomes black, or the pixels around it would take it over
	float3 LimitLight(float3 light)
	{
		return min(max(light, 0.0), MAX_MIRROR_LIGHT);
	}

	// Whether a ray meets the side of a surface that the screen shows. Normal maps make this uncertain at shallow angles, so
	// slightly turned away still counts
	bool MeetsShownSide(uint2 pixel, float3 direction)
	{
		static const float MOST = 0.2;
		float3 position, normal;
		LoadSurface(pixel, position, normal);
		return dot(normal, direction) < MOST;
	}

	// Linear light that a pixel shows, with something added to its encoded colour. The reflections of smooth surfaces are not on
	// screen yet while their own rays are traced, so the probes stand in for them
	float3 ScreenLight(uint2 pixel, float3 added = 0.0)
	{
		float3 light = ColorManagement::SceneToLinear(PreExposure::Decode(ColorTexture[InputTexel(ColorTexture, pixel)].rgb + added));
#if !defined(WATER)
		Mirror mirror;
		[branch] if (LoadMirror(pixel, mirror))
			light += ReflectanceTexture[pixel] * mirror.share * GatherReflection(mirror.position + FrameBuffer::CameraPosAdjust.xyz, mirror.normal, -normalize(mirror.position), mirror.roughness);
#endif
		return light;
	}
}

#endif  // __RTGI_MIRROR_RAYS_HLSLI__
