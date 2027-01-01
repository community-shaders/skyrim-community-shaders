#ifndef __PHYSICAL_SKY_ORG_HANDLES_DEPENDENCY_HLSL__
#define __PHYSICAL_SKY_ORG_HANDLES_DEPENDENCY_HLSL__

// Physical Sky's pixel-stage resources for DCLF's sky and water draws. They are too many for the push block, so the draw's latch holds their
// heap indices, in the order of kLatchedTextureRegisters (DCLF's PhysicalSky.h).
struct PhysSkyOrgHandles
{
	uint4 Textures[4];  // t61, t62, t63, t64, t66, t67, t69, t106, t109, t110, t111, t112, t113, t114, t115, unused
	uint4 Samplers;     // SampTr, SampSv, unused, unused
	// Atmosphere and Fog's luminance, transmittance and parameters, then the view medium's cloud depth, which only the water family fills.
	uint4 Medium;
};

#if defined(CS_ORG_BINDLESS)
// Physical Sky's header asks ViewAtmosphere::Enabled() whether the medium replaces its aerial perspective and AP shadow.
#	define VIEW_ATMOSPHERE_ORG_HANDLES
#	define PHYS_SKY_ORG_HANDLES(H)                                     \
		static uint OrgHandle_TexTrLut = H.Textures[0].x;               \
		static uint OrgHandle_TexSvLut = H.Textures[0].y;               \
		static uint OrgHandle_TexApLut = H.Textures[0].z;               \
		static uint OrgHandle_TexApShadow = H.Textures[0].w;            \
		static uint OrgHandle_TexSkyTail = H.Textures[1].x;             \
		static uint OrgHandle_TexVolCubeDepth = H.Textures[1].y;        \
		static uint OrgHandle_MeanProfile = H.Textures[1].z;            \
		static uint OrgHandle_TexDiskPhaseLut = H.Textures[1].w;        \
		static uint OrgHandle_TexLightningReflection = H.Textures[2].x; \
		static uint OrgHandle_TexVolTr = H.Textures[2].y;               \
		static uint OrgHandle_TexVolLum = H.Textures[2].z;              \
		static uint OrgHandle_TexShadowVolume = H.Textures[2].w;        \
		static uint OrgHandle_TexLightningChannels = H.Textures[3].x;   \
		static uint OrgHandle_TexVolCubeTr = H.Textures[3].y;           \
		static uint OrgHandle_TexVolCubeLum = H.Textures[3].z;          \
		static uint OrgHandle_SampTr = H.Samplers.x;                    \
		static uint OrgHandle_SampSv = H.Samplers.y;                    \
		static uint OrgHandle_ViewAtmosphereLuminance = H.Medium.x;     \
		static uint OrgHandle_ViewAtmosphereTransmittance = H.Medium.y; \
		static uint OrgHandle_ViewAtmosphereData = H.Medium.z;          \
		static uint OrgHandle_TexMediumCloudDepth = H.Medium.w;
#endif

#endif  // __PHYSICAL_SKY_ORG_HANDLES_DEPENDENCY_HLSL__
