#include "RTGI/MirrorRays.hlsli"
#if defined(PHYSICAL_SKY) && !defined(WATER)
#	include "PhysicalSky/Common.hlsli"
#endif

// Adds the reflections to all pixels of water or smooth surfaces, from the areas that had a ray in this frame. For water this
// is the last part of a deferred composite: Water.hlsl has drawn it without its reflection, into MainRW
#if defined(WATER)
Texture2D<float4> Samples : register(t14);
Texture2D<float4> WaveTexture : register(t11);   // The second output of Water.hlsl. z is 0 without water
Texture2D<float> Ranges : register(t38);         // Per area, the distance of what its ray hit
Texture2D<uint2> Rest : register(t39);           // Per area, the pixel with the ray, see PackRest
TextureCube<float4> CubeMapTex : register(t13);  // The game's sky and distant land
#else
Texture2D<float4> BlurredSamples : register(t11);  // Made by BlurMirrorsCS, one texel per area and layer
Texture2D<float> Reach : register(t38);            // Distance of their surface from the camera
#endif
RWTexture2D<float4> MainRW : register(u0);

namespace RTGI
{
#if !defined(WATER)
	// Weights of a quadratic B-spline for three samples, at up to half a step from the middle one. Smoother than linear, which
	// would show the grid
	float3 Spline(float x)
	{
		return float3(0.5 * (0.5 - x) * (0.5 - x), 0.75 - x * x, 0.5 * (0.5 + x) * (0.5 + x));
	}

	// Mean of the blurred samples around a place on screen, in pixels: of the nearest four, or smoothly of nine. They stand for the middles of
	// their areas. shown is the share of them on the plane of the mirror, and normal, if it is needed, that about which their rays were
	// reflected. False without any
	bool SampleAreas(float2 at, Mirror mirror, float3 face, bool smooth, bool needsNormal, out float4 light, out float3 normal, out float shown)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01, LEAST = 1e-3;
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(mirror.position);
		float2 place = PlaceInAreas(at);
		int2 first = int2(floor(smooth ? place - 0.5 : place)), last = int2((Dimensions + MIRROR_AREA - 1) / MIRROR_AREA) - 1;
		float2 share = place - float2(first);
		float3 across = smooth ? Spline(share.x - 1.0) : float3(1.0 - share.x, share.x, 0.0), down = smooth ? Spline(share.y - 1.0) : float3(1.0 - share.y, share.y, 0.0);
		uint side = smooth ? 3 : 2;
		// Points at one depth are spaced evenly on screen
		float3 origin = ScreenPosition(MIRROR_AREA / 2, 0.5), right = ScreenPosition(uint2(MIRROR_AREA + MIRROR_AREA / 2, MIRROR_AREA / 2), 0.5) - origin;
		float3 below = ScreenPosition(uint2(MIRROR_AREA / 2, MIRROR_AREA + MIRROR_AREA / 2), 0.5) - origin;
		float weightSum = 0.0;
		light = 0.0;
		shown = 0.0;
		normal = 0.0;
		[loop] for (uint i = 0; i < side * side; i++)
		{
			int2 corner = int2(i % side, i / side), area = clamp(first + corner, 0, last);
			float3 toward = normalize(origin + float(area.x) * right + float(area.y) * below);
			// The layer that is nearest to the plane. One without a sample has no reach
			float least = tolerance;
			bool known = false;
			uint2 from = 0;
			[loop] for (uint layer = 0; layer < MIRROR_LAYERS; layer++)
			{
				uint2 texel = LayerTexel(area, layer);
				float reach = Reach[texel], away = abs(dot(toward * reach - mirror.position, face));
				if (reach > 0.0 && away <= least) {
					least = away;
					known = true;
					from = texel;
				}
			}
			[branch] if (known)
			{
				float near = across[corner.x] * down[corner.y], weight = near + LEAST;
				light += weight * BlurredSamples[from];
				weightSum += weight;
				shown += near;
				if (needsNormal)
					normal += weight * PickNormal(MirrorPixels[from]);
			}
		}
		light /= max(weightSum, 1e-9);
		normal /= max(length(normal), 1e-9);
		return weightSum > 0.0;
	}

	// Light from the blurred samples, which show a mirror without the fine normal map. That turns the reflection of a pixel elsewhere, so this
	// looks where the mirror shows that. As far as something else is there, or the edge of the screen, the light at the pixel itself stands in.
	// False without any sample
	bool UpscaleAreas(uint2 pixel, Mirror mirror, float3 face, out float3 light)
	{
		static const float FLAT = 0.9998;  // Cosine between the normal of the pixel and that of the mirror up to which it does not matter
		float4 here, there;
		float3 normal, ignored;
		float shown;
		bool found = SampleAreas(float2(pixel) + 0.5, mirror, face, false, true, here, normal, shown);
		[branch] if (!found)
			found = SampleAreas(float2(pixel) + 0.5, mirror, face, true, true, here, normal, shown);
		light = here.rgb;
		[branch] if (found && dot(mirror.normal, normal) <= FLAT)
		{
			// A mirror shows a place where it would be behind the surface. Its distance changes smoothly from area to area, or
			// their borders would show
			float3 direction = LeaveFace(reflect(normalize(mirror.position), mirror.normal), face);
			float3 image = mirror.position + here.a * reflect(direction, normal);
			float4 clip = mul(FrameBuffer::CameraViewProj, float4(image, 1.0));
			float2 at = (clip.xy / max(clip.w, 1e-3) * float2(0.5, -0.5) + 0.5) * float2(Dimensions);
			float inside = InsideScreen(at);
			[branch] if (inside > 0.0)
			{
				if (SampleAreas(clamp(at, 0.0, float2(Dimensions)), mirror, face, true, false, there, ignored, shown))
					light = lerp(light, there.rgb, saturate(shown) * inside);
			}
		}
		return found;
	}

	// Share of the light of a surface that reaches the camera through the haze and the clouds that DeferredCompositeCS has laid over it. With
	// View Atmosphere both come later
	float ThroughHaze(uint2 pixel, float3 position)
	{
		float share = 1.0;
#	if defined(PHYSICAL_SKY)
		[branch] if (SharedData::physSkyData.enabled && !SharedData::PostWaterComposite)
		{
			// The haze has been multiplied with the colour of the scene, the clouds with linear light
			share = ColorManagement::SceneToLinear(PhysSky::SampleAp(normalize(position), length(position), 0.0, LinearClampSampler).w);
			if (SharedData::physSkyData.enableVolumetricClouds)
				share *= PhysSky::TexVolTr[pixel];
		}
#	endif
		return share;
	}

	// How far the rays count for a pixel. A normal can point its reflection deep into its own surface, such as that of a puddle on a wall. A ray
	// along the surface would then find the sky, where there is only the wall
	float RaysCount(uint2 pixel, Mirror mirror)
	{
		static const float SLIGHT = 0.3, DEEP = 1.0;  // Sine of the angle below the surface
		float count = 1.0;
		[branch] if (!IsFirstPerson(pixel))
			count = 1.0 - smoothstep(SLIGHT, DEEP, -dot(reflect(normalize(mirror.position), mirror.normal), FaceNormal(pixel, mirror.position)));
		return count;
	}
#else
	// Mean of the samples of the four areas around a place on screen, in pixels, from those on the same plane. range is the distance of what they
	// show, where near things count more, and shown the share of the areas with a sample. False without any
	bool SampleWater(float2 at, Mirror mirror, out float4 light, out float range, out float shown)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01, LEAST = 1e-3;  // Units, share of the distance
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(mirror.position), weightSum = 0.0, near = 0.0;
		float2 place = (at - 0.5) / float(MIRROR_AREA), share = frac(place);  // On open water the first pixel of an area has the ray
		int2 first = int2(floor(place)), areas = int2((Dimensions + MIRROR_AREA - 1) / MIRROR_AREA);
		light = 0.0;
		shown = 0.0;
		[loop] for (uint i = 0; i < 4; i++)
		{
			int2 corner = int2(i & 1, i >> 1), area = clamp(first + corner, 0, areas - 1);  // The last one stands in for those past the edge
			float4 found = Samples[area];
			if (found.a < 0.0)
				continue;
			uint2 from = min(uint2(area) * MIRROR_AREA + PixelOf(Rest[area].x & 0xFFFF), Dimensions - 1);
			if (abs(dot(ScreenPosition(from, SceneDepthTexture[from]) - mirror.position, mirror.normal)) > tolerance)
				continue;
			// Near a shore another pixel has the ray. LEAST is for where only a far one is left
			float2 away = max(1.0 - abs(float2(from) + 0.5 - at) / float(MIRROR_AREA), 0.0);
			float weight = away.x * away.y + LEAST;
			light += weight * found;
			near += weight / max(Ranges[area], 1.0);
			weightSum += weight;
			// Of the areas, not of the rays, whose places change
			float2 covered = lerp(1.0 - share, share, float2(corner));
			shown += covered.x * covered.y;
		}
		range = weightSum / max(near, 1e-9);
		light /= max(weightSum, 1e-9);
		return weightSum > 0.0;
	}

	// What the rays show for a pixel of water. They treat it as flat, so this looks where flat water would show the place that
	// the wave reflects. As far as that is past the shore or the edge of the screen, the wave does not count. False if no ray is near
	bool RayReflection(uint2 pixel, Mirror mirror, float3 up, float3 direction, out float4 light)
	{
		mirror.normal = up;
		float range, ignored, shown;
		bool found = SampleWater(float2(pixel) + 0.5, mirror, light, range, shown);
		[branch] if (found)
		{
			// A mirror shows a place where it would be behind the surface
			float3 image = mirror.position + range * reflect(LeaveFace(direction, up), up);
			float4 clip = mul(FrameBuffer::CameraViewProj, float4(image, 1.0)), there;
			float2 at = (clip.xy / max(clip.w, 1e-3) * float2(0.5, -0.5) + 0.5) * float2(Dimensions);
			float inside = InsideScreen(at);
			[branch] if (inside > 0.0)
			{
				if (SampleWater(clamp(at, 0.5, float2(Dimensions) - 0.5), mirror, there, ignored, shown))
					light = lerp(light, there, saturate(shown) * inside);
			}
		}
		return found;
	}

	void CompositeWater(uint2 pixel)
	{
		float4 waves = WaveTexture[pixel];
		if (waves.z <= 0.0)
			return;
		Mirror mirror;
		LoadMirror(pixel, mirror);
		float3 up = mirror.normal, view = normalize(mirror.position);
		mirror.normal = -GBuffer::DecodeNormal(waves.xy);
		up *= dot(up, mirror.normal) < 0.0 ? -1.0 : 1.0;
		float3 direction = reflect(view, lerp(up, mirror.normal, abs(waves.w) - 1.0));

		// The cube map is read for each pixel, unfiltered, so that the sky stays sharp. What is near covers it: as the rays show
		// it, or else, without a ray nearby, roughly as the probes do
		float3 farLight;
		[branch] if (waves.w > 0.0)
			farLight = ColorManagement::SceneToLinear(CubeMapTex.SampleLevel(LinearClampSampler, direction, 0.0).rgb);
		else farLight = HasSky() ? FilteredSky.SampleLevel(LinearClampSampler, direction, 0.0).rgb : FarAmbient(direction, true);
		float4 light;
		[branch] if (!RayReflection(pixel, mirror, up, direction, light))
		{
			light = ReflectProbes(mirror.position + FrameBuffer::CameraPosAdjust.xyz, up, -view, direction, 0.0);
			light.a = 1.0 - light.a;
		}
		float3 reflected = ColorManagement::LinearToScene(light.rgb + (1.0 - light.a) * farLight);
		float4 water = MainRW[pixel];
		MainRW[pixel] = float4(water.rgb + PreExposure::Encode(reflected) * waves.z, water.a);
	}
#endif
}

#if defined(WATER)
[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	if (all(pixel < RTGI::Dimensions))
		RTGI::CompositeWater(pixel);
}
#else
[numthreads(RTGI::MIRROR_TILE, RTGI::MIRROR_TILE, 1)] void main(uint2 group : SV_GroupID, uint2 at : SV_GroupThreadID) {
	uint2 tile;
	if (!RTGI::ListedTile(group.y * RTGI::TILE_GROUPS_X + group.x, tile))
		return;
	uint2 pixel = tile * RTGI::MIRROR_TILE + at;
	RTGI::Mirror mirror;
	if (any(pixel >= RTGI::Dimensions) || !RTGI::LoadMirror(pixel, mirror))
		return;
	float3 face = RTGI::MirrorFace(pixel, mirror, mirror.normal);
	// DeferredCompositeCS has left out the share of the rays
	float3 light;
	bool found = RTGI::UpscaleAreas(pixel, mirror, face, light);
	[branch] if (!found)
		light = RTGI::GatherReflection(mirror.position + FrameBuffer::CameraPosAdjust.xyz, mirror.normal, -normalize(mirror.position), mirror.roughness) * RTGI::OpenShare(pixel, mirror, mirror.normal);
	float4 main = MainRW[pixel];
	float3 color = ColorManagement::SceneToLinear(PreExposure::Decode(main.rgb));
	// A reflection that points into the surface shows the surface itself
	light = lerp(color, light, RTGI::RaysCount(pixel, mirror));
	color += RTGI::ReflectanceTexture[pixel] * mirror.share * RTGI::ThroughHaze(pixel, mirror.position) * light;
	MainRW[pixel] = float4(PreExposure::Encode(ColorManagement::LinearToScene(color)), main.a);
}
#endif
