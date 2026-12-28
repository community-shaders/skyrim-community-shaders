
#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
Texture2D<float3> SpecularTexture : register(t0);
Texture2D<unorm float3> AlbedoTexture : register(t1);
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<float3> MasksTexture : register(t3);
Texture2D<unorm float> Masks2Texture : register(t9);

RWTexture2D<float4> MainRW : register(u0);
RWTexture2D<float4> NormalTAAMaskSpecularMaskRW : register(u1);
RWTexture2D<float2> MotionVectorsRW : register(u2);

// 24/32-bit depth: TerrainBlending ON -> R32_FLOAT (no unorm),
// OFF -> R24_UNORM_X8_TYPELESS game depth (unorm).
#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t4);
#else
Texture2D<unorm float> DepthTexture : register(t4);
#endif

Texture2D<float3> ReflectanceTexture : register(t5);

#if defined(IBL)
#	define IBL_DEFERRED
#	include "IBL/IBL.hlsli"
#endif

#if defined(RAYTRACED_GI)
Texture2D<float3> RTGIIrradianceTexture : register(t10);       // Mean radiance, linear
Texture2D<unorm float4> RTGIOcclusionTexture : register(t11);  // Bent normal, and ambient visibility in w
Texture2D<float4> RTGIDynamicTexture : register(t12);          // Dynamic objects in reflections: premultiplied linear light, and their share

SamplerState LinearSampler : register(s0);

#	include "RTGI/Forward.hlsli"
#endif

#if defined(PHYSICAL_SKY)
#	define PS_DEFERRED_RSRCS
#	define PS_DEFERRED_SAMPLERS
// t16 TexApLut, t17 TexApShadow, t18 TexVolTr, t19 TexVolLum, t20 TexShadowVolume, s1 SampSv
#	include "PhysicalSky/Common.hlsli"
#endif

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside screen bounds
	if (any(dispatchID.xy >= uint2(SharedData::BufferDim.xy)))
		return;

	float2 uv = float2(dispatchID.xy + 0.5) * SharedData::BufferDim.zw;
	uv *= FrameBuffer::DynamicResolutionParams2.xy;  // adjust for dynamic res

	float3 normalGlossiness = NormalRoughnessTexture[dispatchID.xy];
	float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);

	float3 diffuseColor = PreExposure::Decode(MainRW[dispatchID.xy].xyz);
	float3 specularColor = PreExposure::Decode(SpecularTexture[dispatchID.xy]);
	float3 albedo = AlbedoTexture[dispatchID.xy];
#if defined(RAYTRACED_GI) || defined(DEBUG)
	const bool subsurfaceSkin = MasksTexture[dispatchID.xy].x > 0.0;
	const float masks2AO = 1.0 - Masks2Texture[dispatchID.xy].x;
	if (subsurfaceSkin)
		albedo *= masks2AO;
#endif

	float depth = DepthTexture[dispatchID.xy];
	float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

	if (depth == 1.0)
		MotionVectorsRW[dispatchID.xy] = MotionBlur::GetSSMotionVector(positionWS, positionWS);  // Apply sky motion vectors

	float glossiness = normalGlossiness.z;

	float3 linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor);
	float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0)).xyz);

#if defined(RAYTRACED_GI)
	// The first person model is drawn after the depth prepass, so there the texture holds the occlusion of what is behind it
	static const float FIRST_PERSON_DEPTH = 18.0;  // Units. Just beyond the near plane, where hardly anything else is
	float4 occlusion = RTGIOcclusionTexture[dispatchID.xy];
	occlusion = SharedData::GetScreenDepth(depth) < FIRST_PERSON_DEPTH ? float4(normalWS, 1.0) : float4(normalize(occlusion.xyz * 2.0 - 1.0), occlusion.w);
	// Leaves are partly transparent, and their gaps are missing from the occluders
	static const float LEAF_OCCLUSION = 0.7;
	if (!subsurfaceSkin && MasksTexture[dispatchID.xy].y > 0.0)
		occlusion.w = lerp(1.0, occlusion.w, LEAF_OCCLUSION);
	[branch] if (RTGI::Grids[0].Diffuse)
	{
		// The game's ambient light was added with the direct light: it is taken out again, and the light the
		// probes gathered takes its place
		float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normalWS)));

#	if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normalWS, positionWS.xyz);
		}
#	endif

		// Scaled to the luminance of the ambient light that the surface's shader added, which is in the mask. That is 0
		// if the shader left the light out, as lit grass does
		directionalAmbientColor *= albedo;
		directionalAmbientColor *= MasksTexture[dispatchID.xy].z / max(Color::RGBToYCoCg(directionalAmbientColor).x, EPSILON_DIVISION);

		{
			float maxScale = 1.0;
			if (directionalAmbientColor.x > 0.0)
				maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
			if (directionalAmbientColor.y > 0.0)
				maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
			if (directionalAmbientColor.z > 0.0)
				maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
			diffuseColor = max(0.0, diffuseColor - directionalAmbientColor * maxScale);
		}

		// The albedo carries the vertex colour, its darkening included
		float3 linAlbedo = ColorManagement::SceneToLinear(albedo);
		linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor) + RTGIIrradianceTexture[dispatchID.xy] * linAlbedo * MultiBounceAO(saturate(linAlbedo), occlusion.w);
	}
#endif

	float3 color = linDiffuseColor + specularColor;

	float3 reflectance = ReflectanceTexture[dispatchID.xy];

	[branch] if (any(reflectance > 0.0))
	{
		float3 view = -normalize(positionWS.xyz);
		float roughness = 1.0 - glossiness;
		float3 reflected;
#if defined(RAYTRACED_GI)
		float3 visible = MultiBounceAO(saturate(reflectance), RTGI::LobeVisibility(occlusion.xyz, occlusion.w, normalWS, RTGI::LobeDirection(normalWS, view, roughness), roughness));
		[branch] if (RTGI::Grids[0].Reflections)
		{
			// Dynamic objects are traced from the surface, so that light is not occluded
			float4 dynamic = RTGIDynamicTexture[dispatchID.xy];
			reflected = RTGI::GatherReflection(positionWS.xyz + FrameBuffer::CameraPosAdjust.xyz, normalWS, view, roughness);
			reflected = reflected * visible * (1.0 - dynamic.w) + dynamic.rgb;
		}
		else reflected = RTGI::FarAmbient(reflect(-view, normalWS), true) * visible;
#else
		// No surroundings to look up: a reflection takes the ambient light of its direction
		float3 direction = reflect(-view, normalWS);
		reflected = Color::Ambient(max(0.0, SharedData::GetAmbient(direction)));
#	if defined(IBL)
		if (SharedData::iblSettings.EnableIBL)
			reflected = ImageBasedLighting::GetDiffuseIBL(reflected, -direction, positionWS.xyz);
#	endif
		reflected = ColorManagement::SceneToLinear(reflected);
#endif
		color += reflectance * reflected;
	}

	color = ColorManagement::LinearToScene(color);

#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && depth < 1 - 1e-6) {
		color.xyz = PhysSky::CompositeAerialPerspective(color.xyz, normalize(positionWS.xyz), dispatchID.xy, length(positionWS.xyz), PhysSky::SampSv);
	}
#endif

#if defined(DEBUG)

	if (uv.x < 0.5 && uv.y < 0.5) {
		color = color;
	} else if (uv.x < 0.5) {
		color = albedo;
	} else if (uv.y < 0.5) {
		color = normalVS;
	} else {
		color = glossiness;
	}

#endif

	MainRW[dispatchID.xy] = float4(PreExposure::Encode(color), 1.0);
	NormalTAAMaskSpecularMaskRW[dispatchID.xy] = float4(GBuffer::EncodeNormalVanilla(normalVS), 0.0, 0.0);
}
