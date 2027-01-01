#ifndef __DCLF_VERTEX_PULL_DEPENDENCY_HLSL__
#define __DCLF_VERTEX_PULL_DEPENDENCY_HLSL__

#include "Common/DeviceRef.hlsli"

// A word holds two indices, the even one in its low half.
uint DCLFPullIndex16(DeviceRef a_indices, uint a_number)
{
	const uint word = DeviceLoad(uint, DeviceRefAdd(a_indices, (a_number * 2) & ~3u));
	return (a_number & 1) ? (word >> 16) : (word & 0xFFFF);
}

// No DCLF pipeline has input assembly. Apart from the object rows, so that a stage that binds none of them (RunGrass.hlsl) can pull too.
#if defined(DCLF_PULLED) || defined(DCLF_PULLED_VERTICES)
// Set by the stage's main before any attribute is read: from the push data (Utility.hlsl, where a call is one pipeline's), the draw's
// pipeline row (Lighting.hlsl, Effect.hlsl) or the instance's mesh row (RunGrass.hlsl).
static uint2 DCLFDrawVertexLayout;

// A stage whose lanes read different geometries' buffers defines its own non-uniform load.
#	ifndef DCLFStreamLoad
#		define DCLFStreamLoad(T, a_ref) DeviceLoad(T, a_ref)
#	endif

// D3D12's SV_InstanceID does not count the draw's first instance. With Shader Model 6.8 a vertex entry also takes SV_StartInstanceLocation
// (DCLF_START_INSTANCE_INPUT, after its SV_InstanceID) and adds it (DCLF_ADD_START_INSTANCE). Otherwise both are empty: Vulkan counts the
// first instance, and D3D12 below 6.8 reads it from a push word.
#	if defined(DCLF_START_INSTANCE)
#		define DCLF_START_INSTANCE_INPUT , uint a_dclfStartInstance : SV_StartInstanceLocation
#		define DCLF_ADD_START_INSTANCE(a_instance) a_instance += a_dclfStartInstance
#	else
#		define DCLF_START_INSTANCE_INPUT
#		define DCLF_ADD_START_INSTANCE(a_instance)
#	endif

// By its buffer view ref: the vertex buffer (stream 0) or a dynamic shape's positions (stream 1).
struct DCLFStream
{
	DeviceRef address;
	uint stride;
};

// Moves each stream's ref to vertex a_index once, so that an attribute adds only its offset.
void DCLFStreamsAt(uint a_index, inout DCLFStream a_first, inout DCLFStream a_second)
{
	a_first.address = DeviceRefAdd(a_first.address, a_index * a_first.stride);
	a_second.address = DeviceRefAdd(a_second.address, a_index * a_second.stride);
}

// Whether the layout has the attribute (BSGraphics::Vertex::Attribute) in either stream (bit 44 + a or 54 + a). The input assembler reads
// a missing one as (0, 0, 0, 1), so the decoders below return that without a load.
bool DCLFHasAttribute(uint a_attribute) { return ((DCLFDrawVertexLayout.y >> (12 + a_attribute)) & 0x401u) != 0; }

// The attribute's ref: its stream as the layout flags it, and its offset the layout's nibble times four, except the position's (0). The
// nibble is bits 4a + 4 of the 64-bit layout: from the land data's (7) on it is in the high word, where a 32-bit shift would wrap.
DeviceRef DCLFAttribute(uint a_attribute, DCLFStream a_first, DCLFStream a_second)
{
	const bool first = ((DCLFDrawVertexLayout.y >> (12 + a_attribute)) & 1) != 0;
	const uint shift = 4 * a_attribute + 4;
	const uint nibble = shift < 32 ? (DCLFDrawVertexLayout.x >> shift) : (DCLFDrawVertexLayout.y >> (shift - 32));
	const uint offset = a_attribute == 0 ? 0 : (nibble & 0xF) * 4;
	return DeviceRefAdd(first ? a_first.address : a_second.address, offset);
}

// c / 255 correctly rounded, as the input assembler converts it. A plain division compiles to a reciprocal and a multiply, half the values
// an ulp off, and a tree's vertex moves along its normal by its colour. The product corrected by its fused remainder is exact for all 256.
float4 DCLFUnorm4(uint a_word)
{
	precise float4 c = float4(a_word & 0xFF, (a_word >> 8) & 0xFF, (a_word >> 16) & 0xFF, a_word >> 24);
	precise float4 q = c * (1.0 / 255.0);
	precise float4 r = mad(-q, 255.0, c);
	precise float4 result = mad(r, 1.0 / 255.0, q);
	return result;
}
float2 DCLFHalf2(uint a_word) { return float2(f16tof32(a_word), f16tof32(a_word >> 16)); }

// Loaded whatever the layout says: every drawable geometry has one. AMD's driver culls a vertex stage's triangles before rasterization
// only when the position does not come from a conditional load.
float4 DCLFPullPosition(DCLFStream a_first, DCLFStream a_second)
{
	return asfloat(DCLFStreamLoad(uint4, DCLFAttribute(0, a_first, a_second)));
}

// In the format of the input layout's element, a_offset bytes into the attribute for its second one (BLENDINDICES, TEXCOORD3). An `if`,
// not `?:`: HLSL 2018's conditional evaluates both sides, and the load would run anyway.
float DCLFPullFloat(uint a_attribute, DCLFStream a_first, DCLFStream a_second)  // R32_FLOAT
{
	if (!DCLFHasAttribute(a_attribute))
		return 0;
	return asfloat(DCLFStreamLoad(uint, DCLFAttribute(a_attribute, a_first, a_second)));
}
float2 DCLFPullHalf2(uint a_attribute, DCLFStream a_first, DCLFStream a_second)  // R16G16_FLOAT
{
	if (!DCLFHasAttribute(a_attribute))
		return float2(0, 0);
	return DCLFHalf2(DCLFStreamLoad(uint, DCLFAttribute(a_attribute, a_first, a_second)));
}
float4 DCLFPullHalf4(uint a_attribute, DCLFStream a_first, DCLFStream a_second)  // R16G16B16A16_FLOAT
{
	if (!DCLFHasAttribute(a_attribute))
		return float4(0, 0, 0, 1);
	const uint2 words = DCLFStreamLoad(uint2, DCLFAttribute(a_attribute, a_first, a_second));
	return float4(DCLFHalf2(words.x), DCLFHalf2(words.y));
}
float4 DCLFPullUnorm4(uint a_attribute, uint a_offset, DCLFStream a_first, DCLFStream a_second)  // R8G8B8A8_UNORM
{
	if (!DCLFHasAttribute(a_attribute))
		return float4(0, 0, 0, 1);
	return DCLFUnorm4(DCLFStreamLoad(uint, DeviceRefAdd(DCLFAttribute(a_attribute, a_first, a_second), a_offset)));
}
#endif  // DCLF_PULLED || DCLF_PULLED_VERTICES

#endif  // __DCLF_VERTEX_PULL_DEPENDENCY_HLSL__
