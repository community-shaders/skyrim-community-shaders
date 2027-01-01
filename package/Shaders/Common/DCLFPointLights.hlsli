#ifndef __DCLF_POINT_LIGHTS_DEPENDENCY_HLSL__
#define __DCLF_POINT_LIGHTS_DEPENDENCY_HLSL__

// A draw's point lights without Light Limit Fix. The engine gives each pass its own in PerGeometry, which a DCLF pipeline's objects share.
// So DCLF latches the frame's point lights into one table at PS b3 (FrameRecords.cpp, Api::PointLight), and each draw picks as the
// engine's light selection (AE 107784) does: the shadow lights in its shadow mask, then the plain lights whose sphere meets its bound,
// at most seven, in the table's order. Requires Common/DCLFObjects.hlsli.
#if defined(DCLF_BINDLESS)

// The CPU's table size (GpuLayouts.h, kPointLightTableLights).
#	if !defined(DCLF_POINT_LIGHT_TABLE_LIGHTS)
#		error "DCLF_POINT_LIGHT_TABLE_LIGHTS is DCLF's program build's (ShaderPrograms.cpp)"
#	endif
#	define kDCLFMaxPointLights DCLF_POINT_LIGHT_TABLE_LIGHTS
#	define kDCLFPointLightShadowChannel 0xFFu  // Mirrors kPointLightShadowChannel. Bits 0-7: a shadow light's mask channel + 1; 0 for a plain light
#	define kDCLFPointLightAffectsLand 0x100u   // Mirrors kPointLightAffectsLand: a plain light the landscape properties take (BSLight +0x61)

struct DCLFPointLight
{
	float4 PositionRadius;  // the light's world position (absolute, as the object rows), its radius in w
	float3 Color;           // its diffuse times its fade and lodDimmer, as SetupGeometry writes PointLightColor
	uint Flags;
};

cbuffer DCLFPointLights : register(b3)
{
	uint4 DCLFPointLightCounts;  // x: the lights in the table, the selectable shadow lights (a channel) first (FrameRecords.cpp)
	DCLFPointLight DCLFPointLightTable[kDCLFMaxPointLights];
};

// The shadow lights come first. The table indices are a byte each.
struct DCLFPointLightSelection
{
	uint Count;
	uint ShadowCount;
	uint2 Indices;
};

// a_bound is the object's world bound: centre, radius. The same for every pixel of the draw.
DCLFPointLightSelection DCLFSelectPointLights(uint a_shadowMask, float4 a_bound)
{
	DCLFPointLightSelection selection;
	selection.Count = 0;
	selection.ShadowCount = 0;
	selection.Indices = 0;
	const uint lights = min(DCLFPointLightCounts.x, kDCLFMaxPointLights);
	[loop] for (uint i = 0; i < lights && selection.Count < 7; i++)
	{
		const DCLFPointLight light = DCLFPointLightTable[i];
		const uint channel = light.Flags & kDCLFPointLightShadowChannel;
		bool taken;
		if (channel != 0) {
			taken = ((a_shadowMask >> (channel - 1)) & 1) != 0;
		} else {
#	if defined(LANDSCAPE)
			if ((light.Flags & kDCLFPointLightAffectsLand) == 0)
				continue;
#	endif
			const float3 offset = light.PositionRadius.xyz - a_bound.xyz;
			const float reach = light.PositionRadius.w + a_bound.w;
			taken = dot(offset, offset) < reach * reach;
		}
		if (taken) {
			const uint shift = (selection.Count & 3) * 8;
			if (selection.Count < 4)
				selection.Indices.x |= i << shift;
			else
				selection.Indices.y |= i << shift;
			selection.ShadowCount += channel != 0 ? 1 : 0;
			selection.Count++;
		}
	}
	return selection;
}

uint DCLFPointLightIndex(DCLFPointLightSelection a_selection, uint a_light)
{
	const uint word = a_light < 4 ? a_selection.Indices.x : a_selection.Indices.y;
	return (word >> ((a_light & 3) * 8)) & 0xFFu;
}

#endif  // DCLF_BINDLESS
#endif  // __DCLF_POINT_LIGHTS_DEPENDENCY_HLSL__
