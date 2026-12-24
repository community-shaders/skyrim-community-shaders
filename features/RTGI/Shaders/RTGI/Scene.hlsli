#ifndef __RTGI_SCENE_HLSLI__
#define __RTGI_SCENE_HLSLI__

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/RayScene.hlsli"
#include "RTGI/Common.hlsli"

// What the probes' rays meet: the ray scene of the world that is drawn. Positions are the world's.
// Some of it they do not see. What stands in for cells that are not loaded counts as far away, as the sky does: the terrain's own
// shadows and the reflected sky have it. Bodies move faster than probes learn, so a ray goes on behind them
namespace RTGI
{
	static const float RAY_SPREAD = 0.22;    // The width of a probe's ray, for the mip of what it hits: its share of the sphere
	static const float HOLE_SPREAD = 0.01;   // And for the holes in what it hits. Finer, as means of leaves and gaps are neither
	static const uint MAX_BODIES = 4;        // That a ray passes through
	static const float BODY_STEP = 0.5;      // How far behind a hit it goes on
	static const float3 SNOW_ALBEDO = float3(0.75, 0.78, 0.82);

	static const uint MATERIAL_TEXCOORD = 32;
	static const uint MATERIAL_FALLOFF = 32;  // An effect's, in its vertex constants
	static const uint MATERIAL_EFFECT = 256;  // BaseColor, BaseColorScale, LightingInfluence
	static const uint MATERIAL_TEXTURES = 784;
	static const uint MATERIAL_SAMPLERS = 848;
	static const uint PALETTE_REGISTER = 4;
	static const uint LAND_LAYERS = 6;

	struct Hit
	{
		float range;
		RaySceneHit at;
		RaySceneObject object;
		uint steps;
	};

	RaySceneFrame LoadScene()
	{
		return RayScene_Load(OrgHandle_RayScene);
	}

	bool StandsIn(RaySceneObject object)
	{
		return (object.Flags & (kRaySceneObjectLod | kRaySceneObjectLodLand | kRaySceneObjectTreeLod)) != 0;
	}

	// Skins: actors and what they wear. Trees in the wind are deformed too
	bool IsBody(RaySceneObject object)
	{
		return (object.Flags & (kRaySceneObjectDeformed | kRaySceneObjectSways | kRaySceneObjectLodLand)) == kRaySceneObjectDeformed;
	}

	// Leaves and nets have no inside
	bool HasHoles(Hit hit)
	{
		return (hit.object.Flags & kRaySceneObjectCutout) != 0;
	}

	bool Trace(float3 origin, float3 direction, float limit, out Hit hit)
	{
		RaySceneFrame scene = LoadScene();
		float3 start = RayScene_ToAnchor(scene, origin);
		float from = 0.0;
		bool found = false, onward = true;
		hit = (Hit)0;
		hit.range = limit;
		[loop] for (uint i = 0; i < MAX_BODIES && onward; i++)
		{
			hit.steps++;
			found = RayScene_Trace(scene, RayScene_Ray(start, direction, from, limit), RAY_FLAG_NONE, kRaySceneAll, HOLE_SPREAD, hit.at);
			onward = false;
			if (found) {
				hit.object = RayScene_Object(scene, hit.at.Object);
				onward = IsBody(hit.object);
				from = hit.at.T + BODY_STEP;
				found = !onward && !StandsIn(hit.object);
			}
		}
		if (found)
			hit.range = hit.at.T;
		return found;
	}

	bool Blocked(float3 origin, float3 direction, float limit)
	{
		RaySceneFrame scene = LoadScene();
		bool blocked = RayScene_Occluded(scene, RayScene_Ray(RayScene_ToAnchor(scene, origin), direction, 0.0, limit), RAY_FLAG_NONE, kRaySceneAll, HOLE_SPREAD);
		// Most rays end here or were free. By what, the first hit in the way does not say
		[branch] if (blocked)
		{
			Hit hit;
			blocked = Trace(origin, direction, limit, hit);
		}
		return blocked;
	}

	// The normal of the face, towards its front
	float3 HitNormal(Hit hit)
	{
		RaySceneTriangle face = RayScene_FetchTriangle(LoadScene(), hit.object, hit.at.Range, hit.at.Primitive);
		float3 a = mul((float3x3)hit.at.ToWorld, face.Position[1] - face.Position[0]);
		float3 b = mul((float3x3)hit.at.ToWorld, face.Position[2] - face.Position[0]);
		float3 n = cross(a, b);
		return n / max(length(n), 1e-20);
	}

	uint MaterialWord(RaySceneObject object, uint at)
	{
		return DeviceLoad(uint, DeviceRefAdd(object.MaterialRow, at));
	}

	float4 MaterialVector(RaySceneObject object, uint at)
	{
		return asfloat(DeviceLoad(uint4, DeviceRefAdd(object.MaterialRow, at)));
	}

	float2 TextureSize(uint index)
	{
		Texture2D<float4> held = ResourceDescriptorHeap[NonUniformResourceIndex(index)];
		float2 size;
		held.GetDimensions(size.x, size.y);
		return size;
	}

	float4 SampleMaterial(uint index, uint samplerIndex, float2 uv, float mip)
	{
		Texture2D<float4> held = ResourceDescriptorHeap[NonUniformResourceIndex(index)];
		SamplerState how = SamplerDescriptorHeap[NonUniformResourceIndex(samplerIndex)];
		return held.SampleLevel(how, uv, mip);
	}

	// The mip where a texel is as wide as the ray, or as its triangle if that is smaller: no light comes from finer detail
	float RayMip(Hit hit, RaySceneTriangle face, uint index)
	{
		return RayScene_Lod(face, hit.at.ToWorld, TextureSize(index), RAY_SPREAD * hit.at.T);
	}

	float3 WorkingAlbedo(float3 texel)
	{
		return Color::Albedo(ColorManagement::DiffuseToWorking(texel));
	}

	// In the scene's own encoding
	float3 HitAlbedo(Hit hit, float3 normal)
	{
		RaySceneFrame scene = LoadScene();
		RaySceneObject object = hit.object;
		RaySceneTriangle face = RayScene_FetchTriangle(scene, object, hit.at.Range, hit.at.Primitive);
		float4 colours[3];
		float4 weights[2][3];
		RayScene_FetchColours(scene, object, hit.at.Range, hit.at.Primitive, colours, weights);
		float2 uv = RayScene_Interpolate(face.Uv, hit.at.Bary);
		float3 tint = RayScene_Interpolate(colours, hit.at.Bary).rgb;

		float3 albedo = 0.5;
		if (object.Texture != 0)
			albedo = WorkingAlbedo(SampleMaterial(object.Texture, object.Sampler, uv, RayMip(hit, face, object.Texture)).rgb);
		bool land = (object.Shading & kRaySceneShadingLandWeights) != 0;
		[branch] if (land)
		{
			float4 first = RayScene_Interpolate(weights[0], hit.at.Bary), second = RayScene_Interpolate(weights[1], hit.at.Bary);
			float shares[LAND_LAYERS] = { first.x, first.y, first.z, first.w, second.x, second.y };
			float4 sum = 0.0;
			[loop] for (uint i = 0; i < LAND_LAYERS; i++)
			{
				uint layer = MaterialWord(object, MATERIAL_TEXTURES + 4 * i);
				if (min(asuint(shares[i]), layer) != 0)
					sum += shares[i] * float4(WorkingAlbedo(SampleMaterial(layer, MaterialWord(object, MATERIAL_SAMPLERS + 4 * i), uv, RayMip(hit, face, layer)).rgb), 1.0);
			}
			if (sum.w > 0.0)
				albedo = sum.rgb / sum.w;
			// The terrain's vertex colours tint it but do not darken it
			tint /= max(max(tint.r, max(tint.g, tint.b)), 1.0 / 255.0);
			if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
				tint = 1.0;
		}
		if (object.Shading & kRaySceneShadingVertexColour)
			albedo *= ColorManagement::SRGBToWorking(tint);
		if (object.Shading & kRaySceneShadingSnow)
			albedo = lerp(albedo, SNOW_ALBEDO, smoothstep(0.4, 0.7, normal.z));
		return albedo;
	}

	// The light an effect adds where a ray passes it, linear. As Effect.hlsl makes it for what takes no light
	float3 GlowAt(Hit hit, float3 direction)
	{
		RaySceneFrame scene = LoadScene();
		RaySceneObject object = hit.object;
		RaySceneTriangle face = RayScene_FetchTriangle(scene, object, hit.at.Range, hit.at.Primitive);
		float4 colours[3];
		float4 weights[2][3];
		RayScene_FetchColours(scene, object, hit.at.Range, hit.at.Primitive, colours, weights);
		float4 vertex = 1.0;
		if (object.Shading & kRaySceneShadingVertexColour)
			vertex = RayScene_Interpolate(colours, hit.at.Bary);
		bool paletteColour = (object.Shading & kRaySceneShadingPaletteColour) != 0, paletteAlpha = (object.Shading & kRaySceneShadingPaletteAlpha) != 0;

		float4 texel = 1.0;
		bool textured = (object.Shading & (kRaySceneShadingTexture | kRaySceneShadingPaletteColour | kRaySceneShadingPaletteAlpha)) != 0;
		if (textured && object.Texture != 0)
			texel = SampleMaterial(object.Texture, object.Sampler, RayScene_Interpolate(face.Uv, hit.at.Bary), RayMip(hit, face, object.Texture));

		float4 material = MaterialVector(object, MATERIAL_EFFECT);
		float scale = asfloat(MaterialWord(object, MATERIAL_EFFECT + 16)), influence = asfloat(MaterialWord(object, MATERIAL_EFFECT + 32));
		float4 emit = float4(f16tof32(object.Emit.x), f16tof32(object.Emit.x >> 16), f16tof32(object.Emit.y), f16tof32(object.Emit.y >> 16));

		material *= paletteColour ? vertex : float4(ColorManagement::SRGBToWorking(vertex.rgb), vertex.a);
		if (object.Shading & kRaySceneShadingFalloff) {
			float4 falloff = MaterialVector(object, MATERIAL_FALLOFF);
			float facing = abs(dot(HitNormal(hit), direction));
			material.a *= lerp(falloff.z, falloff.w, smoothstep(0.0, 1.0, saturate((facing - falloff.x) / (falloff.y - falloff.x))));
		}
		float alpha = material.a * emit.a;
		if (!(object.Shading & kRaySceneShadingIgnoreTextureAlpha) && !paletteAlpha)
			alpha *= texel.a;
		uint palette = MaterialWord(object, MATERIAL_TEXTURES + 4 * PALETTE_REGISTER);
		uint paletteSampler = MaterialWord(object, MATERIAL_SAMPLERS + 4 * PALETTE_REGISTER);
		if (paletteAlpha && palette != 0)
			alpha = SampleMaterial(palette, paletteSampler, float2(texel.a, alpha), 0.0).a;
		float3 colour = ColorManagement::TextureToWorking(texel.rgb) * material.rgb;
		if (paletteColour && palette != 0)
			colour = ColorManagement::TextureToWorking(SampleMaterial(palette, paletteSampler, float2(texel.g, material.r), 0.0).rgb);
		colour *= scale * lerp(1.0, emit.rgb * Color::ParticleEffectMult(), influence);
		return max(0.0, ColorManagement::SceneToLinear(Color::AdditiveEffect(Color::EffectMult(max(0.0, colour)), false, true))) * saturate(alpha);
	}

	// The light of the effects a ray passes through. They block nothing, so a few of them are gone through in turn
	float3 GlowAlong(float3 origin, float3 direction, float limit)
	{
		static const uint LAYERS = 4;
		static const float STEP = 0.5;
		RaySceneFrame scene = LoadScene();
		float3 start = RayScene_ToAnchor(scene, origin);
		float3 light = 0.0;
		float from = 0.0;
		bool found = true;
		[loop] for (uint i = 0; i < LAYERS && found; i++)
		{
			Hit hit = (Hit)0;
			found = RayScene_Trace(scene, RayScene_Ray(start, direction, from, max(limit, from)), RAY_FLAG_NONE, kRaySceneEffects, HOLE_SPREAD, hit.at);
			if (found) {
				hit.range = hit.at.T;
				hit.object = RayScene_Object(scene, hit.at.Object);
				if (hit.object.Shading & kRaySceneShadingGlows)
					light += GlowAt(hit, direction);
				from = hit.range + STEP;
			}
		}
		return light;
	}
}

#endif  // __RTGI_SCENE_HLSLI__
