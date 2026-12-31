#if !defined(WATER)
#	define FINE_MAPS
#endif
#include "RTGI/MirrorRays.hlsli"

// Adds the reflections to all pixels of water or smooth surfaces, from the areas that had a ray in this frame. For water this
// is the last part of a deferred composite: Water.hlsl has drawn it without its reflection, into MainRW
#if defined(WATER)
Texture2D<float4> Samples : register(t14);
Texture2D<float4> WaveTexture : register(t11);   // The second output of Water.hlsl. z is 0 without water
Texture2D<float> Ranges : register(t38);         // Per area, the distance of what its ray hit
TextureCube<float4> CubeMapTex : register(t13);  // The game's sky and distant land
#else
Texture2D<float4> BlurredSamples : register(t11);  // Made by BlurMirrorsCS, one texel per area and layer
Texture2D<float> Reach : register(t38);            // Distance of their surface from the camera
Texture2D<uint> MirrorPixels : register(t39);      // Made by SelectMirrorsCS
#endif
RWTexture2D<float4> MainRW : register(u0);

#if !defined(WATER)
static const uint AREAS = 2;  // Per side of a tile
static const uint LISTS = AREAS * AREAS * RTGI::MIRROR_LAYERS, CORNERS = 8;
groupshared uint GroupBent;  // Whether a normal map turns any reflection of the tile
// Of each layer of each area: its surface, relative to the camera, and whether there is any
groupshared float3 GroupSurfaces[LISTS];
groupshared float3 GroupFaces[LISTS];
groupshared bool GroupFound[LISTS];
// Of the probes around each of them: how much they count, the state of their sharp map, and where the surface is, seen from them
groupshared float GroupWeights[LISTS * CORNERS];
groupshared uint GroupStates[LISTS * CORNERS];
groupshared float3 GroupAway[LISTS * CORNERS];
#endif

namespace RTGI
{
#if !defined(WATER)
	// Weights of a cubic B-spline for the four samples around a place between the second and third. Smoother than linear, which
	// would show the grid
	float4 Spline(float x)
	{
		float y = 1.0 - x, x2 = x * x, y2 = y * y;
		return float4(y2 * y, 4.0 - 6.0 * x2 + 3.0 * x2 * x, 4.0 - 6.0 * y2 + 3.0 * y2 * y, x2 * x) / 6.0;
	}

	// Mean of the blurred samples around a place on screen, in pixels: of the nearest four, or smoothly of 16. They stand for the middles of
	// their areas. shown is the share of them on the plane of the mirror. False without any
	bool SampleAreas(float2 at, Mirror mirror, float3 face, bool smooth, out float4 light, out float shown)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01, LEAST = 1e-3;
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(mirror.position);
		float2 place = PlaceInAreas(at), share = frac(place);
		int2 first = int2(floor(place)) - 1, last = int2((Dimensions + MIRROR_AREA - 1) / MIRROR_AREA) - 1;
		float4 across = smooth ? Spline(share.x) : float4(0.0, 1.0 - share.x, share.x, 0.0), down = smooth ? Spline(share.y) : float4(0.0, 1.0 - share.y, share.y, 0.0);
		// Points at one depth are spaced evenly on screen
		float3 origin = ScreenPosition(MIRROR_AREA / 2, 0.5), right = ScreenPosition(uint2(MIRROR_AREA + MIRROR_AREA / 2, MIRROR_AREA / 2), 0.5) - origin;
		float3 below = ScreenPosition(uint2(MIRROR_AREA / 2, MIRROR_AREA + MIRROR_AREA / 2), 0.5) - origin;
		float weightSum = 0.0;
		light = 0.0;
		shown = 0.0;
		[loop] for (uint i = 0; i < (smooth ? 16 : 4); i++)
		{
			int2 corner = smooth ? int2(i & 3, i >> 2) : int2(i & 1, i >> 1) + 1, area = clamp(first + corner, 0, last);
			float3 toward = normalize(origin + float(area.x) * right + float(area.y) * below);
			// The layer that is nearest to the plane
			float least = tolerance;
			float4 found = NO_MIRROR;
			[loop] for (uint layer = 0; layer < MIRROR_LAYERS; layer++)
			{
				uint2 texel = LayerTexel(area, layer);
				float4 sampled = BlurredSamples[texel];
				float away = abs(dot(toward * Reach[texel] - mirror.position, face));
				if (sampled.a >= 0.0 && away <= least) {
					least = away;
					found = sampled;
				}
			}
			if (found.a >= 0.0) {
				float near = across[corner.x] * down[corner.y], weight = near + LEAST;
				light += weight * found;
				weightSum += weight;
				shown += near;
			}
		}
		light /= max(weightSum, 1e-9);
		return weightSum > 0.0;
	}

	// The first person model has no depth that tells the face of a surface. The blurred samples show about what the mean normal around a pixel
	// reflects, so that takes its place
	float3 MeanNormal(uint2 pixel, float3 normal)
	{
		static const int REACH = MIRROR_AREA / 2;
		float3 sum = normal;
		[unroll] for (uint i = 0; i < 4; i++)
		{
			uint2 beside = uint2(clamp(int2(pixel) + (int2(i & 1, i >> 1) * 2 - 1) * REACH, 0, int2(Dimensions) - 1));
			float3 position, other;
			[branch] if (IsFirstPerson(beside) && LoadSurface(beside, position, other))
				sum += other;
		}
		return normalize(sum);
	}

	// Weighs one of the probes around one of the surfaces of a tile. They change little within an area, so its pixels share them
	void WeighAround(uint2 tile, uint thread)
	{
		uint list = thread / CORNERS, corner = thread % CORNERS, probe = 0;
		uint2 area = tile * AREAS + uint2(list / MIRROR_LAYERS % AREAS, list / MIRROR_LAYERS / AREAS), from = 0;
		float3 face = 0.0;
		bool found = false;
		GroupWeights[thread] = 0.0;
		GroupStates[thread] = 0;
		[branch] if (all(area * MIRROR_AREA < Dimensions))
			found = UnpackPick(MirrorPixels[LayerTexel(area, list % MIRROR_LAYERS)], area, from, face);
		if (corner == 0)
			GroupFound[list] = found;
		[branch] if (found)
		{
			float3 toward = AreaDirection(area), surface = toward * PlaneDistance(toward, ScreenPosition(from, SceneDepthTexture[from]), face);
			float3 place = surface + FrameBuffer::CameraPosAdjust.xyz;
			GridPair grids = FindGrids(place);
			GridCell at = CellOf(grids, grids.share > 0.5 ? 1 : 0, place, face, -toward);
			Knowledge cell = (Knowledge)0;
			GroupWeights[thread] = WeighProbe(at, corner, place, face, cell, probe);
			GroupStates[thread] = ProbeHarmonics[FINE_STATES + probe].x;
			GroupAway[thread] = place - (float3(at.corner + CellCorner(corner)) * at.spacing + UnpackOffset(ProbeOffset[probe], at.spacing));
			if (corner == 0) {
				GroupSurfaces[list] = surface;
				GroupFaces[list] = face;
			}
		}
	}

	// Light of the sharp maps at a pixel, filtered by its roughness, in two directions: where the normal map reflects to, and where the face
	// without it does. range: roughly the distance of what is reflected. Returns how much of the light they know
	float ReflectDetail(uint2 at, Mirror mirror, float3 face, float3 directions[2], float range, out float3 light[2])
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01, LEAST_ALIKE = 0.8, LEAST_SHARE = 0.1;
		light[0] = light[1] = 0.0;
		uint first = (at.y / MIRROR_AREA * AREAS + at.x / MIRROR_AREA) * MIRROR_LAYERS, list = LISTS, i;
		float nearest = TOLERANCE + TOLERANCE_SHARE * length(mirror.position);
		[unroll] for (i = first; i < first + MIRROR_LAYERS; i++)
		{
			float away = GroupFound[i] ? abs(dot(GroupSurfaces[i] - mirror.position, face)) : 1e9;
			if (away <= nearest && dot(GroupFaces[i], face) >= LEAST_ALIKE) {
				nearest = away;
				list = i;
			}
		}
		if (list >= LISTS)
			return 0.0;
		float whole = 0.0, known = 0.0;
		[unroll] for (i = 0; i < CORNERS; i++)
			whole += GroupWeights[list * CORNERS + i];
		float least = LEAST_SHARE * whole;
		float2 open = 0.0;
		whole = 0.0;
		[loop] for (i = list * CORNERS; i < (list + 1) * CORNERS; i++)
		{
			float weight = max(GroupWeights[i] - least, 0.0);
			whole += weight;
			uint state = GroupStates[i];
			weight *= FineShare(state);
			[branch] if (weight > 0.0)
			{
				float3 away = GroupAway[i] + mirror.position - GroupSurfaces[list];
				[unroll] for (uint j = 0; j < 2; j++)
				{
					float4 found = FineLobe(state, ReflectionParallax ? normalize(away + range * directions[j]) : directions[j], mirror.roughness);
					light[j] += weight * found.rgb;
					open[j] += weight * found.w;
				}
				known += weight;
			}
		}
		[branch] if (any(open > 0.0))
		{
			[unroll] for (uint j = 0; j < 2; j++)
			{
				float4 sky = FilteredSky.SampleLevel(LinearClampSampler, directions[j], mirror.roughness * LAST_CUBE_MIP);
				light[j] += open[j] * sky.rgb * sky.w;
			}
		}
		light[0] /= max(known, 1e-6);
		light[1] /= max(known, 1e-6);
		return known / max(whole, 1e-6);
	}

	static const float FLAT = 0.9998;  // Cosine between the normal map and the face up to which it does not matter

	// Light from the blurred samples, which show a flat mirror. The normal map turns the reflection of a pixel elsewhere. The sharp maps tell how
	// much brighter or darker it is there. As far as they are missing, the place where the mirror shows it does. As far as something else is
	// there, the light at the pixel itself stands in. False without any sample
	bool UpscaleAreas(uint2 pixel, Mirror mirror, float3 face, out float3 light)
	{
		float3 view = -normalize(mirror.position), direction = LeaveFace(LobeDirection(mirror.normal, view, mirror.roughness), face);
		float4 here, there;
		float shown;
		bool found = SampleAreas(float2(pixel) + 0.5, mirror, face, false, here, shown);
		[branch] if (!found)
			found = SampleAreas(float2(pixel) + 0.5, mirror, face, true, here, shown);
		light = here.rgb;
		if (!found || dot(mirror.normal, face) > FLAT)
			return found;
		float3 directions[2] = { direction, LobeDirection(face, view, mirror.roughness) }, detail[2];
		float known = ReflectDetail(pixel % MIRROR_TILE, mirror, face, directions, here.a, detail);
		float3 turned = here.rgb * min((detail[0] + 1e-6) / (detail[1] + 1e-6), 1.0) + max(detail[0] - detail[1], 0.0);
		[branch] if (known < 0.99)
		{
			// A mirror shows a place where it would be behind the surface. Its distance changes smoothly from area to area, or
			// their borders would show
			float3 image = mirror.position + here.a * reflect(direction, face);
			float4 clip = mul(FrameBuffer::CameraViewProj, float4(image, 1.0));
			float2 at = (clip.xy / max(clip.w, 1e-3) * float2(0.5, -0.5) + 0.5) * float2(Dimensions);
			if (SampleAreas(clamp(at, 0.0, float2(Dimensions)), mirror, face, true, there, shown))
				light = lerp(light, there.rgb, saturate(shown));
		}
		light = lerp(light, turned, saturate(known));
		return true;
	}
#else
	// Mean of the samples near a pixel, from those on the same plane. False without any
	bool Upscale(uint2 pixel, Mirror mirror, out float4 light)
	{
		// All rays have the same place in their area, so a pixel is between four of them
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01, LEAST = 1e-6;  // Units, share of the distance
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(mirror.position);
		int2 first = int2((pixel + MIRROR_AREA - RayPixel(0)) / MIRROR_AREA) - 1, areas = int2((Dimensions + MIRROR_AREA - 1) / MIRROR_AREA);
		float weightSum = 0.0;
		light = 0.0;
		[loop] for (uint i = 0; i < 4; i++)
		{
			int2 area = first + int2(i & 1, i >> 1);
			if (any(area < 0) || any(area >= areas))
				continue;
			uint2 from = RayPixel(area);
			float2 away = max(1.0 - abs(float2(from) - float2(pixel)) / float(MIRROR_AREA), 0.0);
			float weight = away.x * away.y;
			float4 found = Samples[area];
			if (weight <= 0.0 || found.a < 0.0 || abs(dot(ScreenPosition(from, SceneDepthTexture[from]) - mirror.position, mirror.normal)) > tolerance)
				continue;
			light += weight * found;
			weightSum += weight;
		}
		light /= max(weightSum, LEAST);
		return weightSum > LEAST;
	}

	// What the rays show for a pixel of water. They treat it as flat, so this looks where flat water would show the place that
	// the wave reflects. Close to the shore that can be past the water, then waves move it less. False if no ray is near
	bool RayReflection(uint2 pixel, float3 position, float3 up, float3 direction, out float4 light)
	{
		// A mirror shows a place where it would be behind the surface
		float3 image = position + Ranges[pixel / MIRROR_AREA] * reflect(LeaveFace(direction, up), up);
		float4 clip = mul(FrameBuffer::CameraViewProj, float4(image, 1.0));
		float2 at = (clip.xy / max(clip.w, 1e-3) * float2(0.5, -0.5) + 0.5) * float2(Dimensions);
		float2 offset = clamp(at, 0.0, float2(Dimensions) - 1.0) - (float2(pixel) + 0.5);
		bool found = false;
		light = 0.0;
		[loop] for (uint i = 0; i < 3 && !found; i++)
		{
			uint2 from = uint2(max(float2(pixel) + 0.5 + offset * (1.0 - 0.5 * i), 0.0));
			Mirror mirror;
			[branch] if (all(from < Dimensions) && LoadMirror(from, mirror))
				found = Upscale(from, mirror, light);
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
		// it, or else as the probes do
		float3 farLight;
		[branch] if (waves.w > 0.0)
			farLight = ColorManagement::SceneToLinear(CubeMapTex.SampleLevel(LinearClampSampler, direction, 0.0).rgb);
		else farLight = HasSky() ? FilteredSky.SampleLevel(LinearClampSampler, direction, 0.0).rgb : FarAmbient(direction, true);
		float4 light;
		[branch] if (!RayReflection(pixel, mirror.position, up, direction, light))
			light = BeyondReach(mirror, direction);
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
[numthreads(RTGI::MIRROR_TILE, RTGI::MIRROR_TILE, 1)] void main(uint2 group : SV_GroupID, uint2 at : SV_GroupThreadID, uint thread : SV_GroupIndex) {
	uint2 tile;
	bool reflects = RTGI::ListedTile(group.y * RTGI::TILE_GROUPS_X + group.x, tile);
	uint2 pixel = tile * RTGI::MIRROR_TILE + at;
	RTGI::Mirror mirror = (RTGI::Mirror)0;
	float3 face = 0.0;
	[branch] if (reflects && all(pixel < RTGI::Dimensions))
	{
		reflects = RTGI::LoadMirror(pixel, mirror);
		[branch] if (reflects)
			face = RTGI::IsFirstPerson(pixel) ? RTGI::MeanNormal(pixel, mirror.normal) : RTGI::FaceNormal(pixel, mirror.position);
	}
	else reflects = false;
	if (thread == 0)
		GroupBent = 0;
	GroupMemoryBarrierWithGroupSync();
	if (reflects && dot(mirror.normal, face) <= RTGI::FLAT)
		InterlockedOr(GroupBent, 1);
	GroupMemoryBarrierWithGroupSync();
	[branch] if (GroupBent)
		RTGI::WeighAround(tile, thread);
	GroupMemoryBarrierWithGroupSync();
	if (!reflects)
		return;
	// DeferredCompositeCS has left out the share of the rays
	float3 light;
	bool found = RTGI::UpscaleAreas(pixel, mirror, face, light);
	[branch] if (!found)
		light = RTGI::GatherReflection(mirror.position + FrameBuffer::CameraPosAdjust.xyz, mirror.normal, -normalize(mirror.position), mirror.roughness) * RTGI::OpenShare(pixel, mirror, mirror.normal);
	float4 main = MainRW[pixel];
	float3 color = ColorManagement::SceneToLinear(PreExposure::Decode(main.rgb)) + RTGI::ReflectanceTexture[pixel] * mirror.share * light;
	MainRW[pixel] = float4(PreExposure::Encode(ColorManagement::LinearToScene(color)), main.a);
}
#endif
