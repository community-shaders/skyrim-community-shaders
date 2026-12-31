#include "RTGI/ReflectionRays.hlsli"
#if defined(PHYSICAL_SKY)
#	include "PhysicalSky/Common.hlsli"
#endif

// Adds the reflections to all pixels of smooth surfaces, from the areas that had a ray in this frame
Texture2D<float4> BlurredSamples : register(t11);  // Made by BlurReflectionsCS, one texel per area and layer
Texture2D<float> Reach : register(t38);            // Distance of their surface from the camera
RWTexture2D<float4> MainRW : register(u0);

namespace RTGI
{
	// Weights of a quadratic B-spline for three samples, at up to half a step from the middle one. Smoother than linear, which
	// would show the grid
	float3 Spline(float x)
	{
		return float3(0.5 * (0.5 - x) * (0.5 - x), 0.75 - x * x, 0.5 * (0.5 + x) * (0.5 + x));
	}

	// Mean of the blurred samples around a place on screen, in pixels: of the nearest four, or smoothly of nine. They stand for the middles of
	// their areas. shown is the share of them on the plane of the reflector, and normal, if it is needed, that about which their rays were
	// reflected. False without any
	bool SampleAreas(float2 at, Reflector reflector, float3 face, bool smooth, bool needsNormal, out float4 light, out float3 normal, out float shown)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01, LEAST = 1e-3;
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(reflector.position);
		float2 place = PlaceInAreas(at);
		int2 first = int2(floor(smooth ? place - 0.5 : place)), last = int2((Dimensions + REFLECTION_AREA - 1) / REFLECTION_AREA) - 1;
		float2 share = place - float2(first);
		float3 across = smooth ? Spline(share.x - 1.0) : float3(1.0 - share.x, share.x, 0.0), down = smooth ? Spline(share.y - 1.0) : float3(1.0 - share.y, share.y, 0.0);
		uint side = smooth ? 3 : 2;
		// Points at one depth are spaced evenly on screen
		float3 origin = ScreenPosition(REFLECTION_AREA / 2, 0.5), right = ScreenPosition(uint2(REFLECTION_AREA + REFLECTION_AREA / 2, REFLECTION_AREA / 2), 0.5) - origin;
		float3 below = ScreenPosition(uint2(REFLECTION_AREA / 2, REFLECTION_AREA + REFLECTION_AREA / 2), 0.5) - origin;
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
			[loop] for (uint layer = 0; layer < REFLECTION_LAYERS; layer++)
			{
				uint2 texel = LayerTexel(area, layer);
				float reach = Reach[texel], away = abs(dot(toward * reach - reflector.position, face));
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
					normal += weight * PickNormal(ReflectionPixels[from]);
			}
		}
		light /= max(weightSum, 1e-9);
		normal /= max(length(normal), 1e-9);
		return weightSum > 0.0;
	}

	// Light from the blurred samples, which show a reflector without the fine normal map. That turns the reflection of a pixel elsewhere, so this
	// looks where the reflector shows that. As far as something else is there, or the edge of the screen, the light at the pixel itself stands in.
	// False without any sample
	bool UpscaleAreas(uint2 pixel, Reflector reflector, float3 face, out float3 light)
	{
		static const float FLAT = 0.9998;  // Cosine between the normal of the pixel and that of the reflector up to which it does not matter
		float4 here, there;
		float3 normal, ignored;
		float shown;
		bool found = SampleAreas(float2(pixel) + 0.5, reflector, face, false, true, here, normal, shown);
		[branch] if (!found)
			found = SampleAreas(float2(pixel) + 0.5, reflector, face, true, true, here, normal, shown);
		light = here.rgb;
		[branch] if (found && dot(reflector.normal, normal) <= FLAT)
		{
			// A mirror shows a place where it would be behind the surface. Its distance changes smoothly from area to area, or
			// their borders would show
			float3 direction = LeaveFace(reflect(normalize(reflector.position), reflector.normal), face);
			float3 image = reflector.position + here.a * reflect(direction, normal);
			float4 clip = mul(FrameBuffer::CameraViewProj, float4(image, 1.0));
			float2 at = (clip.xy / max(clip.w, 1e-3) * float2(0.5, -0.5) + 0.5) * float2(Dimensions);
			float inside = InsideScreen(at);
			[branch] if (inside > 0.0)
			{
				if (SampleAreas(clamp(at, 0.0, float2(Dimensions)), reflector, face, true, false, there, ignored, shown))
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
#if defined(PHYSICAL_SKY)
		[branch] if (SharedData::physSkyData.enabled && !SharedData::PostWaterComposite)
		{
			// The haze has been multiplied with the colour of the scene, the clouds with linear light
			share = ColorManagement::SceneToLinear(PhysSky::SampleAp(normalize(position), length(position), 0.0, LinearClampSampler).w);
			if (SharedData::physSkyData.enableVolumetricClouds)
				share *= PhysSky::TexVolTr[pixel];
		}
#endif
		return share;
	}
}

[numthreads(RTGI::REFLECTION_TILE, RTGI::REFLECTION_TILE, 1)] void main(uint2 group : SV_GroupID, uint2 at : SV_GroupThreadID) {
	uint2 tile;
	if (!RTGI::ListedTile(group.y * RTGI::TILE_GROUPS_X + group.x, tile))
		return;
	uint2 pixel = tile * RTGI::REFLECTION_TILE + at;
	RTGI::Reflector reflector;
	if (any(pixel >= RTGI::Dimensions) || !RTGI::LoadReflector(pixel, reflector))
		return;
	float3 face = RTGI::ReflectorFace(pixel, reflector, reflector.normal);
	// DeferredCompositeCS has left out the share of the rays
	float3 light;
	bool found = RTGI::UpscaleAreas(pixel, reflector, face, light);
	[branch] if (!found)
		light = RTGI::GatherReflection(reflector.position + FrameBuffer::CameraPosAdjust.xyz, reflector.normal, -normalize(reflector.position), reflector.roughness) * RTGI::OpenShare(pixel, reflector, reflector.normal);
	float4 main = MainRW[pixel];
	float3 color = ColorManagement::SceneToLinear(PreExposure::Decode(main.rgb));
	// FollowReflectionsCS has done the same for the reflector's normal. Normal maps turn that of a pixel further, and at shallow angles often a little
	// below the surface
	light = lerp(light, color, RTGI::ShowsItself(reflector, reflector.normal, face, 0.3, 1.0));
	color += RTGI::ReflectanceTexture[pixel] * reflector.share * RTGI::ThroughHaze(pixel, reflector.position) * light;
	MainRW[pixel] = float4(PreExposure::Encode(ColorManagement::LinearToScene(color)), main.a);
}
