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
#if defined(EXP_HEIGHT_FOG)
#	include "ExponentialHeightFog/VolumetricFogCommon.hlsli"
#endif
#if defined(PHYSICAL_SKY)
#	define PHYSSKY_CACHED_DIRLIGHT_TR
#	include "PhysicalSky/Common.hlsli"
#endif

namespace RTGI
{
	StructuredBuffer<LightLimitFix::Light> Lights : register(t9);
	TextureCube<float3> SkyTexture : register(t10);
	StructuredBuffer<uint> LightCells : register(t24);  // Written by RTGIScene::LightGrid: header, list start per cell, lists

	// Mirrors Deferred::DirectionalShadowLightData
	struct SunMapPlaces
	{
		column_major float4x4 near[2];  // World to shadow map, finest first
		column_major float4x4 inverse[2];
		float2 ends;
		float2 starts;
		float farEnd;  // 0 without a third map
		uint3 pad;
		column_major float4x4 far;
	};
	Texture2DArray<float> SunMaps : register(t26);  // The game's directional shadow maps. Unbound where they are not valid
	StructuredBuffer<SunMapPlaces> SunMapPlace : register(t27);
	Texture2DArray<float> LightMaps : register(t28);  // The game's shadow maps of this frame's shadowed lights
	cbuffer LightMapCB : register(b1)
	{
		LightLimitFix::LocalShadowData LightMapPlaces[4];  // Mirrors ViewAtmosphere::PrepareLocalShadows
	};

	static const float SURFACE_OFFSET = 1.0;    // Offset of a shadow ray's origin against self intersection
	static const float LIGHT_CLEARANCE = 40.0;  // Shadow rays stop this far before the light, so that its lamp does not block it
	static const float TRACED_ERROR = 4.0;      // Largest distance of a traced surface behind the rasterised one
	static const float FAR = 1e6;

	// Set for hits that a reflection shows directly. They get the light of surfaces on screen. All others only bounce light,
	// to which the settings for bounced light apply
	static bool ShownDirectly = false;

	float3 SkyColor(float3 direction, float mip)
	{
		return max(0.0, ColorManagement::SceneToLinear(SkyTexture.SampleLevel(LinearClampSampler, direction, mip)));
	}

	// Snow albedo: the object's snow tint times the mean of the snow texture
	float3 SnowColor(uint flags)
	{
		float3 v = float3(uint3(flags >> 16, flags >> 21, flags >> 27) & uint3(0x1F, 0x3F, 0x1F)) / float3(31.0, 63.0, 31.0), snow = v * v;
		// Glowing instances have no bits left for the tint: uses that of most mountains
		if (flags & INSTANCE_GLOWS)
			snow = ColorManagement::SRGBToWorking(float3(0.475, 0.518, 0.569)) * ColorManagement::DiffuseToWorking(float3(0.81, 0.81, 0.81));
		return Color::Albedo(snow);
	}

	float3 HitAlbedo(Hit hit, float3 normal)
	{
		float3 albedo = Color::LambertAlbedo(HitColor(hit));
		uint flags = LoadInstance(hit.instance).flags;
		[branch] if (flags & INSTANCE_SNOW)
		{
			// Stands in for the game's noise texture and normal maps, which soften the snow's edge
			static const float SPREAD = 0.2;
			float steep = float(flags >> 6 & 0x1FF) / 511.0;
			float upward = normal.z * (flags & INSTANCE_SNOW_WHOLE ? 1.0 : HitSnow(hit));
			albedo = lerp(albedo, SnowColor(flags), smoothstep(steep - SPREAD, steep + SPREAD, upward));
		}
		// Blends towards the water's colour with depth: deep in x, shallow in y
		if (UnderWater(hit)) {
			uint4 colors = Samples[LoadInstance(hit.water).firstSample];
			float2 depth = WaterDepth(hit);
			albedo = lerp(albedo, lerp(UnpackColor(colors.y), UnpackColor(colors.x), depth.x), depth.y);
		}
		return albedo;
	}

	// Light of an effect the ray passed through, scaled as in Effect.hlsl for its kind
	float3 EffectLight(Hit hit)
	{
		static const uint BLENDED = 0, SPRITE = 1, FIRE = 2;  // Mirrors EffectKind in SceneTracker.cpp
		float3 light = 0.0;
		[branch] if (hit.effect < hit.range)
		{
			uint kind = uint(GlowColors[LoadInstance(hit.effectInstance).flags >> 16].w);
			light = kind == BLENDED ? Color::EffectMult(hit.effectColor) : Color::AdditiveEffect(hit.effectColor, kind == FIRE, kind == SPRITE);
		}
		return ColorManagement::SceneToLinear(light);
	}

	// Sun transmittance through terrain shadows, cloud shadows, fog and the atmosphere, as in the raster shaders
	float3 SunLeft(float3 position)
	{
		float3 left = 1.0;
		[branch] if (HasSky())
		{
#if defined(TERRAIN_SHADOWS)
			left *= TerrainShadows::GetTerrainShadow(position, LinearClampSampler);
#endif
#if defined(CLOUD_SHADOWS)
			left *= CloudShadows::GetCloudShadowMult(position - FrameBuffer::CameraPosAdjust.xyz, LinearClampSampler);
#endif
		}
#if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled)
			left *= ExponentialHeightFog::GetSunlightFogAttenuation(position, 0.0);
#endif
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			left *= PhysSky::SampleDirLightTr(LinearClampSampler) * PhysSky::GetDirlightTransmittance(position, LinearClampSampler, true);
#endif
		return left;
	}

	// Sun visibility from the finest of the game's shadow maps that covers the position. The maps also contain casters
	// outside the view. False if a shadow ray is needed: where no map covers the position, and in interiors, as the
	// maps do not contain the windows that let the sun in
	bool MappedSun(float3 position, float3 normal, float3 sunDirection, out float seen)
	{
		static const float OFF_SURFACE = 1.5, TO_SUN = 1.0;  // Texels, against shadow acne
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

	// Light visibility from a shadow map: one kept by Light Limit Fix, or else the game's of this frame. A spot light's
	// map also applies its cone. False without a map. surface is relative to the camera
	bool MappedLight(LightLimitFix::Light light, float3 surface, float3 normal, float3 toLight, float range, out float seen)
	{
		static const float OFF_SURFACE = 4.0;  // Texels, which are about range / size wide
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
		// A hemisphere light's map does not cover what is behind the light, where the game leaves it unshadowed
		if (uint(place.Params.x) == LightLimitFix::LOCAL_SHADOW_TYPE_HEMISPHERE && mul(place.ShadowProj, float4(position + eye - place.Origin.xyz, 1.0)).z < -1.0)
			return false;
		[branch] if (kept) seen = LightLimitFix::GetLocalShadow(LightLimitFix::LocalShadowMaps, LinearClampSampler, place, light.localShadowIndex, position, eye, towards, false, 0.0, 1.0 / float(size), 1, 0.0);
		else seen = LightLimitFix::GetLocalShadow(LightMaps, LinearClampSampler, place, (uint)place.Params2.z, position, eye, towards, false, 0.0, place.Params2.w, 1, 0.0);
		return true;
	}

	// First and last + 1 index into LightCells of the lights near a position relative to the camera. Mirrors
	// RTGIScene::LightGrid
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

	// Weight for picking a light. Without linear lighting the game sums lights in gamma space, where the linear result
	// grows about with the square
	float3 LightShare(float3 light)
	{
#if defined(ENABLE_LL)
		return light;
#else
		return light * light;
#endif
	}

	// Radiance reflected by a hit: sun, point lights and the probes' light from earlier frames. Point lights with a
	// shadow map, from the game or Light Limit Fix, are all evaluated. Of the others, one is picked in proportion to
	// its unshadowed light. If the sun has no shadow map there either, the shadow ray goes to one of the two, picked in
	// the same way. Dividing by the probabilities is unbiased.
	// Without linear lighting the sum is taken in gamma space, so sun and point lights together give more than the sum
	// of both alone. That excess is a third candidate, which needs both to be visible
	float3 ShadeHit(float3 position, float3 normal, float3 albedo, float3 glow, float3 view, uint seed)
	{
		if (!ShownDirectly)
			albedo = pow(abs(albedo), BounceExponent);
		float3 sunDirection = normalize(SharedData::DirLightDirection.xyz);
		float3 sun = Color::DirectionalLight(SharedData::DirLightColor.xyz) * saturate(dot(normal, sunDirection));
		// Without the probes' diffuse light, surfaces on screen keep the game's directional and ambient light
		bool likeGame = ShownDirectly && GameLight;
		uint sunMode = likeGame ? 0 : SunMode;
		if (ShownDirectly && sunMode)
			sun = 0.0;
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
			// Reservoir sampling that reuses one random number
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
		if (any(sun > 0.0) && ((!SharedData::HasDirectionalShadows && sunMode != 2) || MappedSun(position, normal, sunDirection, sunSeen))) {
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
			// The picked light's share of all point lights, over its probability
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

		float3 around = 0.0;
		if (MultiBounce && !likeGame)
			around = GatherIrradiance(position, normal, view, false, ShownDirectly ? SurfaceAmbient : 0.0);
		[branch] if (ShownDirectly)
			around = AddAmbient(around, normal, likeGame ? 1.0 : SurfaceAmbient);
		else if (HitAmbient > 0.0)
		{
			// Every bounce adds the ambient light again, which between bright walls would grow to several times the game's. It
			// is added in full until the probes' light is as bright, and fades out until that is twice as bright
			float3 ambient = HitAmbient * FarAmbient(normal, false);
			float reached = Color::RGBToLuminance(around) / max(Color::RGBToLuminance(ambient), 1e-6);
			around += ambient * saturate(2.0 - reached);
		}
		return radiance + min(ColorManagement::SceneToLinear(albedo), 0.9) * around;
	}

	// Radiance of a hit, seen through water if there is any. Water also reflects the probes' light
	float3 HitRadiance(Hit hit, float3 position, float3 normal, float3 albedo, float3 glow, float3 view, uint seed)
	{
		static const float3 up = float3(0.0, 0.0, 1.0);
		float under = UnderWater(hit) ? hit.range - hit.surface : 0.0, depth = WaterDepth(hit).y;
		float3 surface = position + view * under;
		// The more the water hides the ground, the closer to its surface it is shaded
		float3 radiance = ShadeHit(lerp(position, surface, depth), depth > 0.0 ? normalize(lerp(normal, up, depth)) : normal, albedo, glow * (1.0 - depth), view, seed);
		[branch] if (MultiBounce && UnderWater(hit))
		{
			static const float WATER_REFLECTANCE = 0.02;
			// Gathers around the half vector of the mirror direction and up: around the mirror direction alone, much of
			// the hemisphere would be water
			float reflectance = lerp(WATER_REFLECTANCE, 1.0, pow(1.0 - saturate(view.z), 5.0));
			radiance = lerp(radiance, GatherTowards(surface, up, view, normalize(reflect(-view, up) + up), false, 0.0), reflectance);
		}
		return radiance;
	}
}

#endif  // __RTGI_SHADING_HLSLI__
