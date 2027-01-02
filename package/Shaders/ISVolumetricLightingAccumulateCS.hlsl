// Dispatched by Features/VolumetricLighting/VolumetricLightingPasses.
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"
#include "Common/VolumetricLightingConstants.hlsli"
#include "Common/VolumetricLightingRepartition.hlsli"

// Interior Sun's window entry maps, one per sun cascade (Common/WindowShadow.hlsli).
#if defined(INTERIOR_SUN_WINDOWS)
#	define VL_GENERATE_WINDOW_ENTRIES(X)               \
		X(SRV, Texture2D<float>, WindowEntriesNear, 75) \
		X(SRV, Texture2D<float>, WindowEntriesFar, 104) \
		X(SRV, Texture2D<float>, WindowEntriesDistant, 107)
#else
#	define VL_GENERATE_WINDOW_ENTRIES(X)
#endif
#define VL_GENERATE_RESOURCES(X)                                                       \
	X(SHARED, ConstantBuffer, Shared, 0)                                               \
	X(SAMPLER, SamplerState, ShadowmapSampler, 0)                                      \
	X(SAMPLER, SamplerState, ShadowmapVLSampler, 1)                                    \
	X(SAMPLER, SamplerState, NoiseSampler, 3)                                          \
	X(SRV, Texture2DArray<float>, ShadowmapTex, 0)                                     \
	X(SRV, Texture2DArray<float>, ShadowmapVLTex, 1)                                   \
	X(SRV, Texture3D<float>, NoiseTex, 3)                                              \
	X(UAV, RWTexture3D<float>, DensityRW, 0)                                           \
	X(LATCH, VolumetricLightingGenerateConstants, PerTechnique, 0)                     \
	X(EXTERN, Texture2D<float2>, ShadowHeightTexture, 60)                              \
	X(EXTERN, TextureCube<float>, CloudShadowsTexture, 25)                             \
	X(EXTERN, Texture3D<float>, TexShadowVolume, 112)                                  \
	X(EXTERN, Texture2D<float4>, MeanProfile, 69)                                      \
	VL_GENERATE_WINDOW_ENTRIES(X)                                                      \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)                                     \
	X(UNREAD, Texture2D<float2>, SharedShadowMap, 18)                                  \
	X(UNREAD, Texture2D<float4>, EnvIBLTexture, 76)                                    \
	X(UNREAD, Texture2D<float4>, SkyIBLTexture, 77)                                    \
	X(UNREAD_LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98)            \
	X(UNREAD, Texture2D<float4>, TexTrLut, 61)                                         \
	X(UNREAD, Texture2D<float4>, TexSvLut, 62)                                         \
	X(UNREAD, Texture3D<float4>, TexApLut, 63)                                         \
	X(UNREAD, Texture2D<unorm float>, TexApShadow, 64)                                 \
	X(UNREAD, Texture2D<float4>, TexSkyTail, 66)                                       \
	X(UNREAD, Texture2D<float4>, TexDiskPhaseLut, 106)                                 \
	X(UNREAD, Texture2D<float4>, TexLightningChannels, 113)                            \
	X(UNREAD, TextureCube<float4>, TexLightningReflection, 109)                        \
	X(UNREAD, Texture2D<float>, TexVolTr, 110)                                         \
	X(UNREAD, Texture2D<float4>, TexVolLum, 111)                                       \
	X(UNREAD, TextureCube<float>, TexVolCubeTr, 114)                                   \
	X(UNREAD, TextureCube<float4>, TexVolCubeLum, 115)                                 \
	X(UNREAD, TextureCube<float4>, TexVolCubeDepth, 67)                                \
	X(UNREAD, Texture3D<float4>, ExponentialHeightFogIntegratedLightScattering, 19)    \
	X(UNREAD, Texture3D<float4>, ExponentialHeightFogIntegratedLightScatteringFar, 22) \
	X(UNREAD, TextureCube<float3>, EnvReflectionsTexture, 30)                          \
	X(UNREAD, TextureCube<float3>, EnvTexture, 31)
ORG_PUSH_BLOCK(VL_GENERATE_RESOURCES(ORG_HANDLE))
VL_GENERATE_RESOURCES(ORG_RESOURCE)

static float4x4 CameraViewProj = float4x4(PerTechnique.Rows[0], PerTechnique.Rows[1], PerTechnique.Rows[2], PerTechnique.Rows[3]);
static float4x4 CameraViewProjInverse = float4x4(PerTechnique.Rows[4], PerTechnique.Rows[5], PerTechnique.Rows[6], PerTechnique.Rows[7]);
// Column-major in the engine's block: each cascade's three columns are three rows (rows 8 to 16).
// Read by offset, since AMD's compiler keeps a static array indexed per thread in scratch memory.
float4x3 ShadowMapProjAt(uint a_cascade)
{
	const uint offset = OrgOffset_PerTechnique + 16 * (8 + 3 * a_cascade);
	return transpose(float3x4(OrgLatch_PerTechnique.Load<float4>(offset), OrgLatch_PerTechnique.Load<float4>(offset + 16),
		OrgLatch_PerTechnique.Load<float4>(offset + 32)));
}
static float3 EndSplitDistances = PerTechnique.Rows[17].xyz;
static float ShadowMapCount = PerTechnique.Rows[17].w;
static float EnableShadowCasting = PerTechnique.Rows[18].x;
static float3 DirLightDirection = PerTechnique.Rows[19].xyz;
static float3 TextureDimensions = PerTechnique.Rows[20].xyz;
static float3 WindInput = PerTechnique.Rows[21].xyz;
static float InverseDensityScale = PerTechnique.Rows[21].w;
static float3 PosAdjust = PerTechnique.Rows[22].xyz;
static float PhaseContribution = PerTechnique.Rows[23].x;
static float PhaseScattering = PerTechnique.Rows[23].y;
static float DensityContribution = PerTechnique.Rows[23].z;

#define VL_INVERSE_REPARTITION(U) VolumetricLightingRepartition::Sample(U, PerTechnique.Rows[24].x)

#include "Common/Math.hlsli"
#include "Common/Random.hlsli"

#if defined(CSHADER)

#	define LinearSampler ShadowmapSampler

#	include "Common/Framebuffer.hlsli"
#	include "Common/SharedData.hlsli"

#	include "Common/ShadowSampling.hlsli"
#	include "Common/WindowShadow.hlsli"

#	if defined(PHYSICAL_SKY)
#		include "Common/PhysicalSky/Common.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler ShadowmapSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

// Mirrors the constant depth biases in kSunDepthBias (ShadowCapability.cpp), in 16-bit shadow map steps
static const float3 CascadeRasterDepthBias = float3(160, 100, 100) / 65535.0;
// Halvings used to place a light edge inside the interval it falls in
static const uint EdgeSearchSteps = 3;
// Distance over which VL fades in, so light shafts don't clip with the camera
static const float NearFadeDistance = 256.0;

/** @brief Shadow test intervals in a depth slice: slices close to the camera are up to 125 units thick and can hide whole shafts. */
uint GetIntervalCount(uint slice)
{
	return slice < 8 ? 8 : slice < 32 ? 2 :
	                                    1;
}

/** @brief Device depth at a normalized depth coordinate of the density volume. */
float GetVolumeDepth(float depthUv)
{
	return VL_INVERSE_REPARTITION(depthUv);
}

/** @brief Camera-relative world position of a point on the screen at the given device depth. */
float3 GetPositionWS(float2 uv, float depth)
{
	float4 positionWS = mul(CameraViewProjInverse, float4(2 * uv.x - 1, 1 - 2 * uv.y, depth, 1));
	return positionWS.xyz * rcp(positionWS.w);
}

/** @brief Whether the sun reaches a camera-relative world position, from the shadow cascades and window panes. */
bool IsSunlit(float3 positionWS, float shadowMapDepth, bool hasWindows)
{
	bool noShadow = !SharedData::InInterior;
	if (EndSplitDistances.z >= shadowMapDepth) {
		uint cascadeIndex = ShadowMapCount >= 3.0f && shadowMapDepth > EndSplitDistances.y ? 2 : shadowMapDepth > EndSplitDistances.x ? 1 :
		                                                                                                                                0;
		float shadowMapThreshold = cascadeIndex == 0 ? 0.01f : 0.0f;
		// Interior walls are thin, so undo the raster bias to keep sunlit air from showing through them
		if (SharedData::InInterior)
			shadowMapThreshold = -CascadeRasterDepthBias[cascadeIndex];
		float4x3 lightProjectionMatrix = ShadowMapProjAt(cascadeIndex);

		float3 positionLS = mul(transpose(lightProjectionMatrix), float4(positionWS, 1)).xyz;
		float shadowMapValue = ShadowmapTex.SampleLevel(ShadowmapSampler, float3(positionLS.xy, cascadeIndex), 0);
		noShadow = shadowMapValue >= positionLS.z - shadowMapThreshold;

		[branch] if (noShadow && EnableShadowCasting < 0.5)
		{
			float shadowMapVLValue = ShadowmapVLTex.SampleLevel(ShadowmapVLSampler, float3(positionLS.xy, cascadeIndex), 0);
			noShadow = noShadow & shadowMapVLValue >= positionLS.z - shadowMapThreshold;
		}

		// Interior Sun clips casters sunward of a window pane, so only air past the pane may be lit
		[branch] if (noShadow && hasWindows)
			noShadow = noShadow & WindowShadow::ActiveVisibility(cascadeIndex, positionLS, false) > 0;
	}

	return noShadow;
}

/** @brief Light scattered towards the camera by a depth slice, given the fraction of it the sun reaches. */
float GetScattering(float3 positionWS, float shadowContribution)
{
	float3 noiseUv = 0.0125 * (InverseDensityScale * (positionWS + WindInput));
	float noise = NoiseTex.SampleLevel(NoiseSampler, noiseUv, 0);
	float densityFactor = noise * (1 - 0.75 * smoothstep(0, 1, saturate(2 * positionWS.z / 300)));
	float densityContribution = lerp(1, densityFactor, DensityContribution);

	float LdotN = dot(normalize(-positionWS), DirLightDirection);
	float phaseFactor = (1 - PhaseScattering * PhaseScattering) * rcp(4 * Math::PI * (1 - LdotN * PhaseScattering));
	float phaseContribution = lerp(1, phaseFactor, PhaseContribution);

#	if defined(TERRAIN_SHADOWS) || defined(CLOUD_SHADOWS)
	shadowContribution *= sqrt(ShadowSampling::GetWorldShadow(positionWS, PosAdjust));
#	endif

#	if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
		shadowContribution *= ExponentialHeightFog::GetSunlightFogAttenuation(positionWS, PosAdjust);
#	endif

#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		shadowContribution *= PhysSky::GetDirlightTransmittance(positionWS + PosAdjust, ShadowmapSampler, true).x;
#	endif

	return shadowContribution * densityContribution * phaseContribution;
}

// Smaller groups avoid this register pressure warning but measure slower
#	pragma warning(disable: 4714)

// Walks one volume column per thread and stores the light accumulated up to each slice, so no raymarch pass is needed.
// The game's IterationIndex offsets are left out: they shift the whole volume every frame, which makes light shafts wobble.
[numthreads(32, 32, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const float2 uv = (dispatchID.xy + 0.5) * rcp(TextureDimensions.xy);
	const uint sliceCount = (uint)TextureDimensions.z;
	const float sliceSize = rcp(TextureDimensions.z);
	const bool hasWindows = SharedData::InInterior && WindowShadow::AnyActive();

	float accumulated = 0;
	float start = -1.5 * sliceSize;
	bool startLit = false;
	[loop] for (uint slice = 0; slice < sliceCount; slice++)
	{
		const float sliceCenter = (slice - 1.0) * sliceSize;
		const uint intervalCount = GetIntervalCount(slice);
		float litSize = 0;
		[loop] for (uint interval = 0; interval < intervalCount; interval++)
		{
			float end = sliceCenter + ((interval + 1.0) / intervalCount - 0.5) * sliceSize;
			float endDepth = GetVolumeDepth(end);
			bool endLit = IsSunlit(GetPositionWS(uv, endDepth), endDepth, hasWindows);
			[branch] if (startLit || endLit)
			{
				float2 litRange = float2(start, end);
				[branch] if (startLit != endLit)
				{
					float2 edgeRange = litRange;
					[unroll] for (uint i = 0; i < EdgeSearchSteps; i++)
					{
						float middle = 0.5 * (edgeRange.x + edgeRange.y);
						float middleDepth = GetVolumeDepth(middle);
						if (IsSunlit(GetPositionWS(uv, middleDepth), middleDepth, hasWindows) == startLit)
							edgeRange.x = middle;
						else
							edgeRange.y = middle;
					}
					float edge = 0.5 * (edgeRange.x + edgeRange.y);
					litRange = startLit ? float2(start, edge) : float2(edge, end);
				}
				float3 litCenterWS = GetPositionWS(uv, GetVolumeDepth(0.5 * (litRange.x + litRange.y)));
				litSize += (litRange.y - litRange.x) * smoothstep(0, NearFadeDistance, length(litCenterWS));
			}
			start = end;
			startLit = endLit;
		}

		// Air in shadow adds nothing, so skip the remaining lookups
		[branch] if (litSize > 0)
			accumulated += GetScattering(GetPositionWS(uv, GetVolumeDepth(sliceCenter)), litSize * sliceCount);
		DensityRW[uint3(dispatchID.xy, slice)] = accumulated;
	}
}
#endif
