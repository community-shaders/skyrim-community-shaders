#ifndef __RTGI_SHADING_HLSLI__
#define __RTGI_SHADING_HLSLI__

#include "Common/ColorManagement.hlsli"
#include "Common/GameFog.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/ViewAtmosphere.hlsli"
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
#	define PHYSSKY_CACHED_DIRLIGHT_TR  // Must come before the fog, which includes the sky too
#	include "PhysicalSky/Common.hlsli"
#endif
#if defined(EXP_HEIGHT_FOG)
#	define SampColorSampler RTGI::LinearClampSampler
#	define FOG_SUNLIGHT RTGI::SunLight
#	include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	undef SampColorSampler
#	undef FOG_SUNLIGHT
#endif

namespace RTGI
{
	StructuredBuffer<LightLimitFix::Light> Lights : register(t9);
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
	static const float LIGHT_CLEARANCE = 40.0;  // Distance from a light within which its lamp does not block it
	static const float TRACED_ERROR = 4.0;      // Largest distance of a traced surface behind the rasterised one
	static const float FAR = 1e6;

	// Albedo of what is projected onto an object from above: its tint times the mean of the texture, which is the same for snow, moss, ash and dust
	float3 SnowColor(uint flags)
	{
		float3 v = float3(uint3(flags >> 16, flags >> 21, flags >> 27) & uint3(0x1F, 0x3F, 0x1F)) / float3(31.0, 63.0, 31.0), snow = v * v;
		// Glowing instances only have snow, and no bits left for the tint: uses that of most mountains
		if (flags & INSTANCE_GLOWS)
			snow = ColorManagement::SRGBToWorking(float3(0.475, 0.518, 0.569)) * ColorManagement::DiffuseToWorking(float3(0.81, 0.81, 0.81));
		return Color::Albedo(snow);
	}

	float3 HitAlbedo(Hit hit, float3 normal)
	{
		float3 albedo = Color::LambertAlbedo(HitColor(hit));
		uint flags = Instances[hit.instance].flags;
		[branch] if (flags & INSTANCE_SNOW)
		{
			// Stands in for the game's noise texture and normal maps, which soften the edge
			static const float SPREAD = 0.2;
			float steep = float(flags >> 6 & 0x1FF) / 511.0;
			float upward = normal.z * (flags & INSTANCE_SNOW_WHOLE ? 1.0 : HitSnow(hit));
			albedo = lerp(albedo, SnowColor(flags), smoothstep(steep - SPREAD, steep + SPREAD, upward));
		}
		// Blends towards the water's colour with depth: deep in x, shallow in y
		if (UnderWater(hit)) {
			uint3 colors = Samples[Instances[hit.water].firstSample];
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
			uint kind = uint(GlowColors[Instances[hit.effectInstance].flags >> 16].w);
			light = kind == BLENDED ? Color::EffectMult(hit.effectColor) : Color::AdditiveEffect(hit.effectColor, kind == FIRE, kind == SPRITE);
		}
		return ColorManagement::SceneToLinear(light);
	}

	// Sun transmittance through terrain shadows, cloud shadows and the clouds of Physical Sky, as in the raster shaders
	float3 SunShade(float3 position)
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
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			left *= PhysSky::GetDirlightTransmittance(position, LinearClampSampler, true);
#endif
		return left;
	}

	// The same with the fog and the atmosphere
	float3 SunLeft(float3 position)
	{
		float3 left = SunShade(position);
#if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled)
			left *= ExponentialHeightFog::GetSunlightFogAttenuation(position, 0.0);
#endif
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			left *= PhysSky::SampleDirLightTr(LinearClampSampler);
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
		static const uint HEADER = 72;
		float3 cell = (place - asfloat(uint3(LightCells[0], LightCells[1], LightCells[2]))) * asfloat(LightCells[3]);
		uint3 counts = uint3(LightCells[4], LightCells[5], LightCells[6]);
		if (any(cell < 0.0) || any(cell >= float3(counts)))
			return 0;
		uint3 at = uint3(cell);
		uint start = HEADER + at.x + counts.x * (at.y + counts.y * at.z);
		return HEADER + counts.x * counts.y * counts.z + 1 + uint2(LightCells[start], LightCells[start + 1]);
	}

	// Bit of an instance's room in the lights' room flags. NO_ROOM if it is in none, or in one that no light is limited to
	static const uint NO_ROOM = 0xFF;
	uint RoomBit(uint room)
	{
		static const uint ROOMS = 8;
		return LightCells[ROOMS + (room >> 2)] >> ((room & 3) * 8) & 0xFF;
	}

	// The game limits some lights to rooms. Objects with NO_ROOM receive all lights. Mirrors LightLimitFix::IsLightIgnored
	bool LightsRoom(LightLimitFix::Light light, uint bit)
	{
		static const uint ROOM_FLAG_COUNT = 128;
		if (bit >= ROOM_FLAG_COUNT || !(light.lightFlags & LightLimitFix::LightFlags::PortalStrict))
			return true;
		return light.roomFlags[bit >> 5] >> (bit & 31) & 1;
	}

	struct LitHit
	{
		float3 light;      // Radiance towards the ray, without what the light around the hit adds
		float3 reflected;  // Share of the light around the hit that it reflects. The caller knows that light
		float3 position;   // Where that light arrives
		float3 normal;
	};

	// The colour that light bounces off
	float3 BounceAlbedo(float3 albedo)
	{
		return pow(abs(albedo), BounceExponent);
	}

	// Takes the Diffuse Colour Boost out of LitHit::reflected, for reflections
	float3 WithoutBoost(float3 albedo)
	{
		return min(ColorManagement::SceneToLinear(albedo) / max(ColorManagement::SceneToLinear(BounceAlbedo(albedo)), 1e-4), 1.0);
	}

	// Radiance that a surface sends out: what it reflects of the sun and of point lights, and its own glow. Only the sun and the
	// game's shadow lights cast shadows. One of these, picked with a probability equal to its share, is looked up in a shadow map
	// that covers the surface, or else traced. The cost of shadows therefore does not grow with the number of lights
	float3 DirectLight(float3 position, float3 normal, float3 albedo, float3 glow, uint room, uint seed)
	{
		float3 sunDirection = normalize(SharedData::DirLightDirection.xyz);
		float3 sun = Color::DirectionalLight(SunLight) * saturate(dot(normal, sunDirection));
		// Rays add the one without shadows by themselves, see AddBouncedSun
		if (SunMode == 1)
			sun = 0.0;
		if (any(sun > 0.0))
			sun *= SunLeft(position);

		static const uint SUN = 0xFFFFFFFF;
		float3 relative = position - FrameBuffer::CameraPosAdjust.xyz;
		bool sunCasts = SharedData::HasDirectionalShadows || SunMode == 2;
		// Sums of the lights without and with shadows. Those with shadows share what they add by their own linear light
		float3 open = sunCasts ? 0.0 : sun, casting = sunCasts ? sun : 0.0;
		float3 shares = ColorManagement::SceneToLinear(casting), picked = shares, toPicked = sunDirection;
		float weightSum = dot(shares, 1.0), weightPicked = weightSum, rangePicked = FAR;
		uint pickedLight = SUN;
		float pick = HashFloat(seed ^ 0x9E3779B9);
		uint2 list = LightsNear(relative);
		uint bit = RoomBit(room);
		[loop] for (uint i = list.x; i < list.y; i++)
		{
			LightLimitFix::Light light = Lights[LightCells[i]];
			float3 toLight = light.positionWS.xyz - relative;
			float range2 = dot(toLight, toLight);
			float facing = dot(toLight, normal);
			if (facing <= 0.0 || range2 >= light.radius * light.radius || !LightsRoom(light, bit))
				continue;
			float range = max(sqrt(range2), 1e-3);
			float3 contribution = Color::PointLight(light.color) * light.fade * LightLimitFix::GetAttenuation(range, light) * (facing / range);
			if (!(dot(contribution, 1.0) > 0.0))
				continue;
			if (!(light.lightFlags & LightLimitFix::LightFlags::ShadowCaster)) {
				open += contribution;
				continue;
			}
			float3 share = ColorManagement::SceneToLinear(contribution);
			float weight = dot(share, 1.0);
			if (!(weight > 0.0))
				continue;
			casting += contribution;
			shares += share;
			weightSum += weight;
			// Reservoir sampling that reuses one random number
			float chance = weight / weightSum;
			if (pick < chance) {
				picked = share;
				pickedLight = LightCells[i];
				toPicked = toLight / range;
				rangePicked = range;
				weightPicked = weight;
				pick /= chance;
			} else {
				pick = (pick - chance) / (1.0 - chance);
			}
		}

		float3 reflected = albedo * Color::BRDFScale;
		float3 radiance = ColorManagement::SceneToLinear(glow + reflected * open);
		[branch] if (weightSum > 0.0)
		{
			// Whether the light's shadow is known without a ray
			float seen = 1.0;
			bool known;
			[branch] if (pickedLight == SUN) known = MappedSun(position, normal, sunDirection, seen);
			else known = MappedLight(Lights[pickedLight], relative, normal, toPicked * rangePicked, rangePicked, seen);
			// Walls that cast no shadow are missing from the maps. In interiors a ray confirms the light, which would leak into
			// the next room otherwise
			LampClearance = pickedLight == SUN ? 0.0 : LIGHT_CLEARANCE;
			Hit shadow;
			[branch] if (!known || (SharedData::InInterior && pickedLight != SUN && seen > 0.0))
				seen *= Trace(position + normal * SURFACE_OFFSET, toPicked, rangePicked, true, seed, shadow) ? 0.0 : 1.0;
			// The picked light stands for all with shadows: its share over its probability. It scales what they add to the
			// other lights, which without linear lighting is more than their own light
			float3 added = ColorManagement::SceneToLinear(glow + reflected * (open + casting)) - radiance;
			radiance += added * picked / max(shares, 1e-12) * (weightSum / weightPicked * seen);
		}
		return radiance;
	}

	// A hit without the light that it reflects
	LitHit GlowingHit(float3 position, float3 normal, float3 albedo, float3 glow)
	{
		LitHit lit;
		lit.light = ColorManagement::SceneToLinear(glow);
		lit.reflected = min(ColorManagement::SceneToLinear(BounceAlbedo(albedo)), 0.9);
		lit.position = position;
		lit.normal = normal;
		return lit;
	}

	LitHit ShadeHit(float3 position, float3 normal, float3 albedo, float3 glow, uint room, uint seed)
	{
		LitHit lit = GlowingHit(position, normal, albedo, glow);
		lit.light = DirectLight(position, normal, BounceAlbedo(albedo), glow, room, seed);
		if (!MultiBounce)
			lit.reflected = 0.0;
		return lit;
	}

	// Light that a ray brings through what it hits, so that places without any light do not turn black. In full from a
	// distance of 10 m on and less before, which keeps corners dark. Rays that miss bring it on top of the sky's light
	float3 LeakedLight(float3 direction, float range)
	{
		static const float FULL_RANGE = 700.0;
		float share = SkylightLeaking * saturate(range / FULL_RANGE);
		float3 light = 0.0;
		[branch] if (share > 0.0)
			light = share * FarRadiance(direction);
		return light;
	}

	// What the air along a ray adds to the light from its end, and what it leaves of that
	struct Air
	{
		float3 added, left;  // Linear
		float4 game, layer;  // Colour and share of the game's fog and of the height fog, which are blended in the scene's encoding
	};

	// The air that the view would have over the same distance. Mirrors ViewMedium.hlsli where that replaces the game's fog, or else
	// ISSAOComposite.hlsl. Under Physical Sky, both the fog and the atmosphere come from the volume that is made for the game's cube map in
	// each frame. It has the shadows of clouds and terrain, as the volume of the view does. It starts at the camera, so other rays only
	// have about the right air
	Air AirAlong(float3 origin, float3 direction, float range)
	{
		Air air;
		air.added = 0.0;
		air.left = 1.0;
		air.game = air.layer = 0.0;
#if defined(PHYSICAL_SKY)
		[branch] if (ViewAtmosphere::ReflectionEnabled())
		{
			ViewAtmosphere::Medium medium = ViewAtmosphere::SampleReflection(PhysSky::SkyViewLutUv(direction, 32u), range, LinearClampSampler);
			air.added = medium.luminance;
			air.left = medium.transmittance;
			return air;
		}
#endif
		float4 game = GameFog::Get(range);
		float3 fog = game.rgb;
		float amount = game.w;
#if defined(IBL)
		if (SharedData::iblSettings.EnableIBL)
			fog = ImageBasedLighting::GetFogIBLColor(fog, direction * range);
#endif
		const bool replaced = SharedData::PostWaterComposite;
		if (replaced)
			fog = amount = 0.0;
#if defined(EXP_HEIGHT_FOG)
		const bool heightFog = SharedData::exponentialHeightFogSettings.enabled;
		if (!heightFog || !ExponentialHeightFog::ShouldDisableVanillaFog())
			air.game = float4(fog, amount);
		[branch] if (heightFog)
		{
			// The light of the sun in the middle of the ray stands for all of it
			float3 sun = HasSky() ? SunShade(origin + 0.5 * range * direction) : 1.0;
			float4 layer = ExponentialHeightFog::GetHeightFogAlongRay(direction * range, origin, direction, SharedData::exponentialHeightFogSettings.startDistance, fog, sun);
			[branch] if (replaced)
			{
				air.added = ColorManagement::SceneToLinear(layer.rgb) * layer.w;
				air.left = 1.0 - layer.w;
			}
			else air.layer = layer;
		}
#else
		air.game = float4(fog, amount);
#endif
		return air;
	}

	// Light from the end of a ray as it arrives at its start. Fire and other effects count as part of the hit behind them
	float3 Through(Air air, float3 light)
	{
		[branch] if (air.game.w > 0.0 || air.layer.w > 0.0)
		{
			float3 color = lerp(ColorManagement::LinearToScene(light), air.game.rgb, air.game.w);
			light = ColorManagement::SceneToLinear(lerp(color, air.layer.rgb, air.layer.w));
		}
		return light * air.left + air.added;
	}

	float3 Fogged(float3 light, float3 origin, float3 direction, float range)
	{
		return Through(AirAlong(origin, direction, range), light);
	}

	// Lights a hit, seen through water if there is any. Water also reflects the probes' light. Without lamps, reflected is also
	// the share of their light, which the caller finds elsewhere
	LitHit LightHit(Hit hit, float3 position, float3 normal, float3 albedo, float3 glow, float3 view, uint room, uint seed, bool lamps = true)
	{
		float3 up = UnderWater(hit) ? WaterNormal(hit) : normal;
		float under = UnderWater(hit) ? hit.range - hit.surface : 0.0, depth = WaterDepth(hit).y;
		float3 surface = position + view * under;
		// The more the water hides the ground, the closer to its surface it is shaded
		float3 shaded = lerp(position, surface, depth), facing = depth > 0.0 ? normalize(lerp(normal, up, depth)) : normal;
		glow *= 1.0 - depth;
		LitHit lit;
		[branch] if (lamps) lit = ShadeHit(shaded, facing, albedo, glow, room, seed);
		else lit = GlowingHit(shaded, facing, albedo, glow);
		[branch] if (MultiBounce && UnderWater(hit))
		{
			static const float WATER_REFLECTANCE = 0.02;
			// Gathers around the half vector of the mirror direction and up: around the mirror direction alone, much of
			// the hemisphere would be water
			float reflectance = lerp(WATER_REFLECTANCE, 1.0, pow(1.0 - saturate(dot(view, up)), 5.0));
			lit.light = lerp(lit.light, GatherTowards(surface, up, view, normalize(reflect(-view, up) + up), false), reflectance);
			lit.reflected *= 1.0 - reflectance;
		}
		return lit;
	}
}

#endif  // __RTGI_SHADING_HLSLI__
