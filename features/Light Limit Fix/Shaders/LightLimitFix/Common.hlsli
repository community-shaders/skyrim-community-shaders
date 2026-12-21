#ifndef __LLF_COMMON_DEPENDENCY_HLSL__
#define __LLF_COMMON_DEPENDENCY_HLSL__

#define NUMTHREAD_X 16
#define NUMTHREAD_Y 16
#define NUMTHREAD_Z 4
#define GROUP_SIZE (NUMTHREAD_X * NUMTHREAD_Y * NUMTHREAD_Z)
#define MAX_CLUSTER_LIGHTS 256

namespace LightFlags
{
	static const uint PortalStrict = (1 << 0);
	static const uint Shadow = (1 << 1);
	static const uint Simple = (1 << 2);
	static const uint ShadowCaster = (1 << 3);
	static const uint LocalShadow = (1 << 4);
	static const uint Lightning = (1 << 5);
	static const uint NoWater = (1 << 6);
	static const uint PlayerAttached = (1 << 7);  // Mirrors LightLimitFix::LightFlags in LightLimitFix.h
	// Lights Screen Space Shadows' local contact pass neither traces nor darkens: a light the player carries would
	// shadow everything it lights with the player's body.
	static const uint ContactShadowExcluded = PlayerAttached;
	// Shadow-mapped lights: the contact pass traces them only a short way, to close the gap the shadow map's depth
	// bias leaves where an object meets the surface it stands on.
	static const uint ShadowMapped = Shadow | LocalShadow;

	static const uint Initialised = (1 << 8);
	static const uint Disabled = (1 << 9);
	static const uint InverseSquare = (1 << 10);
	static const uint Linear = (1 << 11);
}

struct ClusterAABB
{
	float4 minPoint;
	float4 maxPoint;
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
