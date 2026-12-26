#ifndef __RTGI_SHADING_HLSLI__
#define __RTGI_SHADING_HLSLI__

#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/LightLimitFix.hlsli"
#include "RTGI/Bvh.hlsli"
#include "RTGI/Gather.hlsli"

#if defined(TERRAIN_SHADOWS)
#	include "TerrainShadows/TerrainShadows.hlsli"
#endif
#if defined(CLOUD_SHADOWS)
#	include "CloudShadows/CloudShadows.hlsli"
#endif
#if defined(PHYSICAL_SKY)
#	define PHYSSKY_CACHED_DIRLIGHT_TR
#	include "PhysicalSky/Common.hlsli"
#endif

namespace RTGI
{
	StructuredBuffer<LightLimitFix::Light> Lights : register(t9);
	TextureCube<float3> SkyTexture : register(t10);
	StructuredBuffer<uint> LightCells : register(t24);  // The grid, then where the list of each cell starts, then the lists

	// Mirrors Deferred::DirectionalShadowLightData
	struct SunMapPlaces
	{
		column_major float4x4 near[2];  // From the world to the place in a map, the finest first
		column_major float4x4 inverse[2];
		float2 ends;
		float2 starts;
		float farEnd;  // 0 without a third
		uint3 pad;
		column_major float4x4 far;
	};
	Texture2DArray<float> SunMaps : register(t26);  // The game's shadow maps of the sun. Nothing is bound where they do not hold
	StructuredBuffer<SunMapPlaces> SunMapPlace : register(t27);
	Texture2DArray<float> LightMaps : register(t28);  // Those of the lights the game shadows this frame
	cbuffer LightMapCB : register(b1)
	{
		LightLimitFix::LocalShadowData LightMapPlaces[4];  // Mirrors ViewAtmosphere::PrepareLocalShadows
	};

	static const float SURFACE_OFFSET = 1.0;    // Where a ray leaves a surface, clear of rounding
	static const float LIGHT_CLEARANCE = 40.0;  // A light's own lamp or flame does not shadow it
	static const float TRACED_ERROR = 4.0;      // The traced surface may lie this much below the drawn one
	static const float FAR = 1e6;

	float3 SkyColor(float3 direction, float mip)
	{
		return max(0.0, ColorManagement::SceneToLinear(SkyTexture.SampleLevel(LinearClampSampler, direction, mip)));
	}

	// What snow reflects: the game's tint for the object over the mean of its texture
	float3 SnowColor(uint flags)
	{
		// Where the glow takes up the bits, that of most mountains
		if (flags & INSTANCE_GLOWS)
			return Color::Albedo(ColorManagement::SRGBToWorking(float3(0.475, 0.518, 0.569)) * ColorManagement::DiffuseToWorking(float3(0.81, 0.81, 0.81)));
		float3 v = float3(uint3(flags >> 16, flags >> 21, flags >> 27) & uint3(0x1F, 0x3F, 0x1F)) / float3(31.0, 63.0, 31.0);
		return Color::Albedo(v * v);
	}

	float3 HitAlbedo(Hit hit, float3 normal)
	{
		float3 albedo = HitColor(hit.instance, hit.primitive, hit.barycentrics);
		uint flags = Instances[hit.instance].flags;
		[branch] if (flags & INSTANCE_SNOW)
		{
			// The game's noise and the detail of its normals spread the edge about this far
			static const float SPREAD = 0.2;
			float steep = float(flags >> 6 & 0x1FF) / 511.0;
			float upward = normal.z * (flags & INSTANCE_SNOW_WHOLE ? 1.0 : VertexAlpha(Instances[hit.instance].firstColor, hit.primitive, hit.barycentrics));
			albedo = lerp(albedo, SnowColor(flags), smoothstep(steep - SPREAD, steep + SPREAD, upward));
		}
		// The more water lies above it, the more of the water's own color
		if (UnderWater(hit)) {
			// Its first two are its colors where it is deep and where it is shallow
			uint first = Instances[hit.water].firstColor;
			float2 depth = WaterDepth(hit);
			albedo = lerp(albedo, lerp(UnpackColor(VertexColors[first + 1]), UnpackColor(VertexColors[first]), depth.x), depth.y);
		}
		return albedo;
	}

	// The light a surface gives of its own, as the game adds it to a surface
	float3 HitGlow(Hit hit, float3 albedo)
	{
		BvhInstance instance = Instances[hit.instance];
		float4 glow = 0.0;
		[branch] if (instance.flags & INSTANCE_GLOWS)
		{
			glow = GlowColors[instance.flags >> 16];
			[branch] if (glow.w > 0.0)
				glow.rgb *= VertexColor(instance.firstColor + uint(glow.w), hit.primitive, hit.barycentrics) * SharedData::linearLightingSettings.glowmapMult;
		}
		return instance.flags & INSTANCE_GLOW_ALONE ? glow.rgb : glow.rgb * albedo;
	}

	// The light of the effect a ray went through
	float3 EffectLight(Hit hit)
	{
		return hit.effect < hit.range ? ColorManagement::SceneToLinear(Color::AdditiveEffect(Color::EffectMult(hit.effectColor), false, true)) : 0.0;
	}

	// What the air, the clouds and the distant land leave of the sun, as where the game lights the same place
	float3 SunLeft(float3 position)
	{
		float3 left = 1.0;
		if (!HasSky())
			return left;
#if defined(TERRAIN_SHADOWS)
		left *= TerrainShadows::GetTerrainShadow(position, LinearClampSampler);
#endif
#if defined(CLOUD_SHADOWS)
		left *= CloudShadows::GetCloudShadowMult(position - FrameBuffer::CameraPosAdjust.xyz, LinearClampSampler);
#endif
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			left *= PhysSky::SampleDirLightTr(LinearClampSampler) * PhysSky::GetDirlightTransmittance(position, LinearClampSampler, true);
#endif
		return left;
	}

	// How much of the sun the game's shadow maps let through to a surface, from the finest map that holds the place.
	// Each holds all that shadows its square, also what is out of view. False where none does.
	// In interiors the panes of the windows decide too, and the maps know nothing of them
	bool MappedSun(float3 position, float3 normal, float3 sunDirection, out float seen)
	{
		static const float OFF_SURFACE = 1.5, TO_SUN = 1.0;  // Texels: past the steps of the map
		seen = 1.0;
		uint size, height, maps;
		SunMaps.GetDimensions(size, height, maps);
		if (maps == 0 || SharedData::InInterior)
			return false;
		SunMapPlaces places = SunMapPlace[0];
		[loop] for (uint map = 0; map < min(maps, places.farEnd > 0.0 ? 3 : 2); map++)
		{
			float4x4 toMap = map == 2 ? places.far : places.near[min(map, 1)];
			float texel = 1.0 / (float(size) * max(length(toMap[0].xyz), 1e-9));
			float3 surface = position + normal * (OFF_SURFACE * texel) + sunDirection * (TO_SUN * texel + TRACED_ERROR);
			float3 place = mul(toMap, float4(surface, 1.0)).xyz;
			float edge = 1.0 / float(size);
			if (any(place.xy < edge) || any(place.xy > 1.0 - edge) || place.z <= 0.0 || place.z >= 1.0)
				continue;
			seen = dot(float4(SunMaps.GatherRed(LinearClampSampler, float3(place.xy, map)) >= place.z), 0.25);
			return true;
		}
		return false;
	}

	// How much of a light its shadow map lets through to a surface, relative to the camera: from those Light Limit Fix
	// keeps, or else from the game's of this frame. A spot light's map also bounds its cone. False where none tells
	bool MappedLight(LightLimitFix::Light light, float3 surface, float3 normal, float3 toLight, float range, out float seen)
	{
		static const float OFF_SURFACE = 4.0;  // Texels, about as wide as the light is far
		seen = 1.0;
		bool kept = light.lightFlags & LightLimitFix::LightFlags::LocalShadow;
		if (!kept && (!(light.lightFlags & LightLimitFix::LightFlags::Shadow) || light.shadowLightIndex >= 4))
			return false;
		uint size, height, maps;
		LightLimitFix::LocalShadowData place;
		[branch] if (kept)
		{
			LightLimitFix::LocalShadowMaps.GetDimensions(size, height, maps);
			place = LightLimitFix::LocalShadows[light.localShadowIndex];
		}
		else
		{
			LightMaps.GetDimensions(size, height, maps);
			place = LightMapPlaces[light.shadowLightIndex];
		}
		if (maps == 0 || place.Params.y <= 0.0)
			return false;
		float off = min(OFF_SURFACE * range / float(size) + TRACED_ERROR, 0.5 * range);
		float3 position = surface + normal * off, eye = FrameBuffer::CameraPosAdjust.xyz, towards = toLight / range;
		// The map of a light that shines one way knows nothing of what lies behind it, where the game leaves it unshadowed
		if (uint(place.Params.x) == LightLimitFix::LOCAL_SHADOW_TYPE_HEMISPHERE && mul(place.ShadowProj, float4(position + eye - place.Origin.xyz, 1.0)).z < -1.0)
			return false;
		[branch] if (kept) seen = LightLimitFix::GetLocalShadow(LightLimitFix::LocalShadowMaps, LinearClampSampler, place, light.localShadowIndex, position, eye, towards, false, 0.0, 1.0 / float(size), 1, 0.0);
		else seen = LightLimitFix::GetLocalShadow(LightMaps, LinearClampSampler, place, (uint)place.Params2.z, position, eye, towards, false, 0.0, place.Params2.w, 1, 0.0);
		return true;
	}

	// The part of the lists with the lights that may reach a place, relative to the camera. Mirrors RTGIScene::LightGrid
	uint2 LightsNear(float3 place)
	{
		static const uint HEADER = 8;
		float3 cell = (place - asfloat(uint3(LightCells[0], LightCells[1], LightCells[2]))) * asfloat(LightCells[3]);
		uint3 counts = uint3(LightCells[4], LightCells[5], LightCells[6]);
		if (any(cell < 0.0) || any(cell >= float3(counts)))
			return 0;
		uint3 at = uint3(cell);
		uint start = HEADER + at.x + counts.x * (at.y + counts.y * at.z);
		return HEADER + counts.x * counts.y * counts.z + 1 + uint2(LightCells[start], LightCells[start + 1]);
	}

	// What a light counts for among others. Where the game adds lights up before its curve, the brighter ones make up
	// more of what comes out than of what went in
	float3 LightShare(float3 light)
	{
#if defined(ENABLE_LL)
		return light;
#else
		return light * light;
#endif
	}

	// The light a surface sends back: the sun and the point lights, shadowed by the hierarchy, and what the
	// probes last gathered. Where the game's shadow maps hold the place, they shadow the sun and the
	// lights that have one, and all of those count. Of the rest a shadow ray goes to the sun or to one of the lights, picked by what it adds before shadows,
	// and brings that over the chance it had: on average the light of all that are not in shadow.
	// Where the game adds lights up before its curve, the sun and the lights together give more than each alone. That
	// part is picked as a third, and is there only if both are seen
	float3 ShadeHit(float3 position, float3 normal, float3 albedo, float3 glow, float3 view, uint seed)
	{
		float3 sunDirection = normalize(SharedData::DirLightDirection.xyz);
		float3 sun = Color::DirectionalLight(SharedData::DirLightColor.xyz) * saturate(dot(normal, sunDirection));
		if (any(sun > 0.0))
			sun *= SunLeft(position);

		float3 relative = position - FrameBuffer::CameraPosAdjust.xyz;
		float3 mapped = 0.0, lights = 0.0, shares = 0.0, picked = 0.0, toPicked = 0.0;
		float weightSum = 0.0, weightPicked = 1.0;
		float pick = HashFloat(seed ^ 0x9E3779B9);
		uint2 list = LightsNear(relative);
		[loop] for (uint i = list.x; i < list.y; i++)
		{
			LightLimitFix::Light light = Lights[LightCells[i]];
			float3 toLight = light.positionWS.xyz - relative;
			float range2 = dot(toLight, toLight);
			float facing = dot(toLight, normal);
			if (facing <= 0.0 || range2 >= light.radius * light.radius)
				continue;
			float range = max(sqrt(range2), 1e-3);
			float3 contribution = Color::PointLight(light.color) * light.fade * LightLimitFix::GetAttenuation(range, light) * (facing / range);
			float mapSeen;
			if (MappedLight(light, relative, normal, toLight, range, mapSeen)) {
				mapped += contribution * mapSeen;
				continue;
			}
			float3 share = LightShare(contribution);
			float weight = share.x + share.y + share.z;
			if (!(weight > 0.0))
				continue;
			lights += contribution;
			shares += share;
			weightSum += weight;
			// What is left of the number after each choice serves the next
			float chance = weight / weightSum;
			if (pick < chance) {
				picked = share;
				toPicked = toLight;
				weightPicked = weight;
				pick /= chance;
			} else {
				pick = (pick - chance) / (1.0 - chance);
			}
		}

		float3 reflected = albedo * Color::BRDFScale, scene = glow;
		scene += reflected * mapped;
		float sunSeen = 1.0;
		if (any(sun > 0.0) && (!SharedData::HasDirectionalShadows || MappedSun(position, normal, sunDirection, sunSeen))) {
			scene += reflected * sun * sunSeen;
			sun = 0.0;
		}
		float3 radiance = ColorManagement::SceneToLinear(scene);
		float3 fromSun = ColorManagement::SceneToLinear(scene + reflected * sun) - radiance;
		float3 fromLights = ColorManagement::SceneToLinear(scene + reflected * lights) - radiance;
		float3 fromBoth = max(ColorManagement::SceneToLinear(scene + reflected * (sun + lights)) - radiance - fromSun - fromLights, 0.0);
#if defined(ENABLE_LL)
		fromBoth = 0.0;
#endif
		float3 weights = float3(dot(fromSun, 1.0), dot(fromLights, 1.0), dot(fromBoth, 1.0));
		float total = weights.x + weights.y + weights.z;
		if (total > 0.0) {
			float part = HashFloat(seed ^ 0x85EBCA6B) * total;
			bool sunOnly = part < weights.x, lightOnly = !sunOnly && part < weights.x + weights.y;
			// Of the point lights' light, what the picked one stands for
			float3 ofPicked = picked / max(shares, 1e-12) * (weightSum / weightPicked);
			float3 brought = sunOnly ? fromSun / weights.x : lightOnly ? fromLights * ofPicked / weights.y :
			                                                             fromBoth * ofPicked / max(weights.z, 1e-12);
			float3 origin = position + normal * SURFACE_OFFSET;
			bool seen = true;
			[loop] for (uint ray = lightOnly ? 1 : 0; ray < (sunOnly ? 1u : 2u) && seen; ray++)
			{
				float range = ray == 0 ? FAR + LIGHT_CLEARANCE : length(toPicked);
				Hit shadow;
				if (range > LIGHT_CLEARANCE)
					seen = !Trace(origin, ray == 0 ? sunDirection : toPicked / range, range - LIGHT_CLEARANCE, true, seed, shadow);
			}
			if (seen)
				radiance += brought * total;
		}

		if (MultiBounce)
			radiance += min(ColorManagement::SceneToLinear(albedo), 0.9) * GatherIrradiance(position, normal, view, false);
		return radiance;
	}

	// The light of what a ray meets. Water also mirrors what lies around it, as broadly as the probes hold it
	float3 HitRadiance(Hit hit, float3 position, float3 normal, float3 albedo, float3 view, uint seed)
	{
		static const float3 up = float3(0.0, 0.0, 1.0);
		float under = UnderWater(hit) ? hit.range - hit.surface : 0.0, depth = WaterDepth(hit).y;
		float3 surface = position + view * under;
		// The more of the light comes from the water, the nearer to its surface
		float3 radiance = ShadeHit(lerp(position, surface, depth), depth > 0.0 ? normalize(lerp(normal, up, depth)) : normal, albedo, HitGlow(hit, albedo) * (1.0 - depth), view, seed);
		[branch] if (MultiBounce && UnderWater(hit))
		{
			static const float WATER_REFLECTANCE = 0.02;
			// Towards the middle between the mirrored way and up: around the first alone, much of the hemisphere is water
			float reflectance = lerp(WATER_REFLECTANCE, 1.0, pow(1.0 - saturate(view.z), 5.0));
			radiance = lerp(radiance, GatherTowards(surface, up, view, normalize(reflect(-view, up) + up), false), reflectance);
		}
		return radiance;
	}
}

#endif  // __RTGI_SHADING_HLSLI__
