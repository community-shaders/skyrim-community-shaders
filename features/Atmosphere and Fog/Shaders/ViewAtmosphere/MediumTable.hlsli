// What the shared volume's programs (Integrate, LightScattering) declare alike. ViewAtmosphereVolume.cpp writes the table and the push block.
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#define VIEW_ATMOSPHERE_ORG_HANDLES
#define VIEW_ATMOSPHERE_CONSTANT_DATA
#include "Common/OrgResources.hlsli"
#include "ViewAtmosphere/MediumTableList.hlsli"

#define VIEW_ATMOSPHERE_TABLE_FIELD(N) uint OrgHandle_##N;
#define VIEW_ATMOSPHERE_TABLE_STATIC(N) static uint OrgHandle_##N = MediumTable.OrgHandle_##N;

// Declared by the headers, never read.
ORG_RESOURCE(UNREAD, Texture3D<float4>, ViewAtmosphereLuminance, 125)
ORG_RESOURCE(UNREAD, Texture3D<float4>, ViewAtmosphereTransmittance, 126)
ORG_RESOURCE(UNREAD, Texture2D<float4>, DepthTexture, 17)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexSvLut, 62)
ORG_RESOURCE(UNREAD, Texture3D<float4>, TexApLut, 63)
ORG_RESOURCE(UNREAD, Texture2D<unorm float>, TexApShadow, 64)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexSkyTail, 66)
ORG_RESOURCE(UNREAD, TextureCube<float4>, TexVolCubeDepth, 67)
ORG_RESOURCE(UNREAD, TextureCube<float4>, TexLightningReflection, 109)
ORG_RESOURCE(UNREAD, Texture2D<float>, TexVolTr, 110)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexVolLum, 111)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexLightningChannels, 113)
ORG_RESOURCE(UNREAD, TextureCube<float>, TexVolCubeTr, 114)
ORG_RESOURCE(UNREAD, TextureCube<float4>, TexVolCubeLum, 115)
