// Dual-target (Common/OrgResources.hlsli). D3D11 binds the registers below. The ORG composite
// (src/ORGDeferredComposite.cpp) passes heap handles in the push block, those of
// the shared constant buffers too (ORG_SHARED_CONSTANTS).
#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

// 24/32-bit depth: TerrainBlending ON -> R32_FLOAT (no unorm),
// OFF -> R24_UNORM_X8_TYPELESS game depth (unorm).
#if defined(TERRAIN_BLENDING)
#	define DEFERRED_COMPOSITE_DEPTH_TEXTURE Texture2D<float>
#else
#	define DEFERRED_COMPOSITE_DEPTH_TEXTURE Texture2D<unorm float>
#endif

// Every permutation's resources: a permutation leaves out what it does not read. The skylighting
// probes (t8) and coverage (t21, t22) and the IBL SH (t14, t15) are declared by their headers.
#define DEFERRED_COMPOSITE_RESOURCES(X)                         \
	X(SHARED, ConstantBuffer, Shared, 0)                        \
	X(SRV, Texture2D<float3>, SpecularTexture, 0)               \
	X(SRV, Texture2D<unorm float3>, AlbedoTexture, 1)           \
	X(SRV, Texture2D<unorm float3>, NormalRoughnessTexture, 2)  \
	X(SRV, Texture2D<float3>, MasksTexture, 3)                  \
	X(SRV, Texture2D<unorm float>, Masks2Texture, 9)            \
	X(UAV, RWTexture2D<float4>, MainRW, 0)                      \
	X(UAV, RWTexture2D<float4>, NormalTAAMaskSpecularMaskRW, 1) \
	X(UAV, RWTexture2D<float2>, MotionVectorsRW, 2)             \
	X(SRV, DEFERRED_COMPOSITE_DEPTH_TEXTURE, DepthTexture, 4)   \
	X(SRV, Texture2D<float3>, ReflectanceTexture, 5)            \
	X(SAMPLER, SamplerState, LinearSampler, 0)                  \
	X(SRV, Texture2D<float3>, RTGIIrradianceTexture, 10)        \
	X(SRV, Texture2D<unorm float4>, RTGIOcclusionTexture, 11)   \
	X(EXTERN, Texture2D<sh2>, EnvIBLTexture, 14)                \
	X(EXTERN, Texture2D<sh2>, SkyIBLTexture, 15)                \
	RTGI_FORWARD_RESOURCES(X)
ORG_PUSH_BLOCK(DEFERRED_COMPOSITE_RESOURCES(ORG_HANDLE))

#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
DEFERRED_COMPOSITE_RESOURCES(ORG_RESOURCE)

#if defined(RAYTRACED_GI)
#	if defined(IBL)
#		define IBL_DEFERRED
#	endif
#	include "RTGI/Forward.hlsli"
#endif

#if defined(IBL)
#	if !defined(RAYTRACED_GI)
#		undef IBL
#	else
#		include "IBL/IBL.hlsli"
#	endif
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
	[branch] if (RTGI::Grids[0].Ready)
	{
		// The game's ambient light was added with the direct light: it is taken out again, and the light the
		// probes gathered takes its place
		float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normalWS)));

#	if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normalWS, positionWS.xyz);
		}
#	endif

		// Leaves and grass let less of it through than this, so it is brought to the brightness they wrote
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
		linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor) + RTGIIrradianceTexture[dispatchID.xy] * linAlbedo * RTGIOcclusionTexture[dispatchID.xy].w;
	}
#endif

	float3 color = linDiffuseColor + specularColor;

#if defined(RAYTRACED_GI)
	float3 reflectance = ReflectanceTexture[dispatchID.xy];

	[branch] if (any(reflectance > 0.0))
	{
		float3 view = -normalize(positionWS.xyz);
		float roughness = 1.0 - glossiness;
		float3 reflected;
		[branch] if (RTGI::Grids[0].Ready)
			reflected = RTGI::GatherReflection(positionWS.xyz + FrameBuffer::CameraPosAdjust.xyz, normalWS, view, roughness);
		else reflected = RTGI::ReflectedAmbient(reflect(-view, normalWS), roughness);
		color += reflectance * reflected * RTGIOcclusionTexture[dispatchID.xy].w;
	}
#endif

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
