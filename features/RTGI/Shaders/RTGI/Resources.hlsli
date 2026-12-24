#ifndef __RTGI_RESOURCES_HLSLI__
#define __RTGI_RESOURCES_HLSLI__

// What every RTGI pass reads and writes, first in each of their shaders. The passes run on the render graph alone, so they build
// with DXC alone. Their handles, their own and their headers', come from one table (RTGI/TableList.hlsli). The push block
// has CS's shared constants, that table, and the frame's values. ORGRTGI.cpp fills all three.
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"
#include "RTGI/TableList.hlsli"

// Must match RTGI::Constants in RTGI.h
struct RTGIFrame
{
	float4 CascadeOrigin[6];  // xyz the point the cascades follow, w spacing
	int4 CascadeBase[6];      // xyz world probe coordinate of the window's corner
	int4 ProbeCounts;         // xyz probes a cascade side, w probes a cascade
	uint CascadeCount;
	uint FullCount;   // Entries that start anew with their first rays, first in the list
	uint SliceCount;  // Entries tracing one slice
	uint SliceRays;
	uint SliceStride;  // Slices a probe
	uint Frame;
	uint LightCount;
	uint BlocksX;
	uint2 Dimensions;
	float Hysteresis;
	float DistanceSharpness;
	float NormalBias;
	float ViewBias;
	float MinFrontfaceDistance;
	float BrightnessThreshold;
	float VariabilityThreshold;
	float VariabilityScale;
	float VariabilityRate;
	float SkyScale;
	uint MultiBounce;
	uint DebugView;
	uint DebugCascade;
	uint Padding;
};

#define RTGI_TABLE_FIELD(N) uint OrgHandle_##N;
struct RTGITable
{
	RTGI_TABLE(RTGI_TABLE_FIELD)
};
#undef RTGI_TABLE_FIELD

#define RTGI_PUSH(X)                       \
	X(SHARED, ConstantBuffer, Shared, 0)   \
	X(LATCH, RTGITable, ProbeTable, 0)     \
	X(CBUFFER, RTGIFrame, ProbeFrame, 1)
ORG_PUSH_BLOCK(RTGI_PUSH(ORG_HANDLE))
ORG_RESOURCE(LATCH, RTGITable, ProbeTable, 0)
ORG_RESOURCE(CBUFFER, RTGIFrame, ProbeFrame, 1)

#define RTGI_TABLE_STATIC(N) static uint OrgHandle_##N = ProbeTable.OrgHandle_##N;
RTGI_TABLE(RTGI_TABLE_STATIC)
#undef RTGI_TABLE_STATIC

// Declared by the headers, never read here
ORG_RESOURCE(UNREAD, Texture2D<float4>, DepthTexture, 17)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexSvLut, 62)
ORG_RESOURCE(UNREAD, Texture3D<float4>, TexApLut, 63)
ORG_RESOURCE(UNREAD, Texture2D<unorm float>, TexApShadow, 64)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexSkyTail, 66)
ORG_RESOURCE(UNREAD, TextureCube<float4>, TexVolCubeDepth, 67)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexDiskPhaseLut, 106)
ORG_RESOURCE(UNREAD, TextureCube<float4>, TexLightningReflection, 109)
ORG_RESOURCE(UNREAD, Texture2D<float>, TexVolTr, 110)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexVolLum, 111)
ORG_RESOURCE(UNREAD, Texture2D<float4>, TexLightningChannels, 113)
ORG_RESOURCE(UNREAD, TextureCube<float>, TexVolCubeTr, 114)
ORG_RESOURCE(UNREAD, TextureCube<float4>, TexVolCubeLum, 115)
ORG_RESOURCE(UNREAD, Texture3D<float4>, ViewAtmosphereLuminance, 125)
ORG_RESOURCE(UNREAD, Texture3D<float4>, ViewAtmosphereTransmittance, 126)

#endif  // __RTGI_RESOURCES_HLSLI__
