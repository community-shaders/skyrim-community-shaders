#ifndef __LLF_COMMON_DEPENDENCY_HLSL__
#define __LLF_COMMON_DEPENDENCY_HLSL__

#define NUMTHREAD_X 16
#define NUMTHREAD_Y 16
#define NUMTHREAD_Z 4
#define GROUP_SIZE (NUMTHREAD_X * NUMTHREAD_Y * NUMTHREAD_Z)
#define MAX_CLUSTER_LIGHTS 256

namespace LightFlags
{
	static const uint PortalStrict = (1 << 0);   // Mirrors LightFlags::PortalStrict
	static const uint Shadow = (1 << 1);         // Mirrors LightFlags::Shadow
	static const uint Simple = (1 << 2);         // Mirrors LightFlags::Simple
	static const uint ShadowCaster = (1 << 3);   // Mirrors LightFlags::ShadowCaster
	static const uint LocalShadow = (1 << 4);    // Mirrors LightFlags::LocalShadow
	static const uint Lightning = (1 << 5);      // Mirrors LightFlags::Lightning
	static const uint NoWater = (1 << 6);        // Mirrors LightFlags::NoWater
	static const uint ContactShadow = (1 << 7);  // Mirrors LightFlags::ContactShadow. Light darkened by Screen Space Shadows' local contact pass.

	static const uint Initialised = (1 << 8);     // Mirrors LightFlags::Initialised
	static const uint Disabled = (1 << 9);        // Mirrors LightFlags::Disabled
	static const uint InverseSquare = (1 << 10);  // Mirrors LightFlags::InverseSquare
	static const uint Linear = (1 << 11);         // Mirrors LightFlags::Linear
}

struct ClusterAABB
{
	float4 minPoint;
	float4 maxPoint;
};

// A frame's values for the cluster shaders. Must match ClusterFrame in LightCulling.cpp.
struct ClusterFrame
{
	float LightsNear;
	float LightsFar;
	uint LightCount;
	uint Pad;
	uint4 ClusterSize;  // the bound buffers' grid. The dispatches cover it in whole groups, so threads outside it return.
};

struct LightGrid
{
	uint offset;
	uint lightCount;
	uint pad0[2];
};

struct Light
{
	float3 color;
	float fade;
	float radius;
	float invRadius;
	float fadeZone;
	float sizeBias;
	float4 positionWS;
	uint4 roomFlags;
	uint lightFlags;
	uint shadowLightIndex;
	uint localShadowIndex;
	uint pad1;
};

#endif  //__LLF_COMMON_DEPENDENCY_HLSL__
