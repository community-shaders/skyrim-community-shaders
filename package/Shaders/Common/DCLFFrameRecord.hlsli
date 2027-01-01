#ifndef __DCLF_FRAME_RECORD_DEPENDENCY_HLSL__
#define __DCLF_FRAME_RECORD_DEPENDENCY_HLSL__

// DCLF's frame record (DrawLayout.h, DrawBindings), read by its buffer view ref.
//
// On Vulkan the pipeline layout maps each register to its entry in the record (VK_EXT_descriptor_heap), so the block addresses in it and in
// a draw's sequence are device addresses. A stage that reads through one turns it into a ref with the record's backings
// (DCLFRefFromBacking), the buffers such addresses point into.
//
// On D3D12 FrameSource.h's rewrite turns every register a pulled build has left into one of these: a texture in the pass's bound table
// (space11, FrameTextureTables), a sampler from the heap at the record's index, a constant buffer as the pass's view of its block. A
// shadow view's layout has no tables, so its textures come from the heap at the record's index. ShaderPrograms puts this header first in
// such a build's source.

#include "Common/DeviceRef.hlsli"

// The pass's push data after the draw's (DrawLayout.h, kFramePushBinding): the frame record's device address for the layout, then its
// ref. D3D12 checks the block against the layout's root constants, so a shadow view's (kShadowPushWords: 14) ends at word 13.
cbuffer DCLFFramePush : register(b191)
{
	uint2 DCLFFrameRecordWords : packoffset(c0.x);
	uint2 DCLFFrameRecordRef : packoffset(c0.z);
#if defined(DCLF_D3D12_SHADOW_FRAME)
	// ShadowViewPass on D3D12: the view block's ref (PerTechnique, b0) and its VS_PerFrame copy's (b12), words 4-7.
	uint4 DCLFShadowPushViewBlocks : packoffset(c1);
	// The zero block's ref, SharedData's constant buffer view (b5), then the frame record's, words 8-11.
	uint4 DCLFShadowPushArena : packoffset(c2);
	// FeatureData's constant buffer view (b6; the second word 0), words 12-13.
	uint2 DCLFShadowPushFeatureData : packoffset(c3.x);
#endif
};

// DrawLayout.h. A backing (RecordBacking) is its ref, address and bytes in 32 bytes.
static const uint kDCLFRecordVertexConstants = 0;   // Mirrors offsetof(DrawBindings, vertexConstants)
static const uint kDCLFRecordPixelConstants = 112;  // Mirrors offsetof(DrawBindings, pixelConstants)
static const uint kDCLFRecordTextures = 224;        // Mirrors offsetof(DrawBindings, textures)
static const uint kDCLFRecordSamplers = 736;        // Mirrors offsetof(DrawBindings, samplers)
static const uint kDCLFRecordBackings = 864;        // Mirrors offsetof(DrawBindings, backings)
static const uint kDCLFBackingFrameConstants = 0;   // Mirrors kBackingFrameConstants
static const uint kDCLFBackingPipelineRows = 1;     // Mirrors kBackingPipelineRows
static const uint kDCLFBackingMaterialRows = 2;     // Mirrors kBackingMaterialRows
static const uint kDCLFBackingShadowRows = 3;       // Mirrors kBackingShadowRows

#if defined(DCLF_D3D12_FRAME) && !defined(__spirv__)
// A D3D12 build reads the record as a constant buffer: bound in a main layout (kFrameTableRecord), in the heap at a push word's index in a
// shadow view (kShadowPushRecordView). Its heap indices are then constants of the draw. A raw load of each would hold a register until
// the texture's last read, and a shadow view's alpha test would wait for it.
struct DCLFFrameRecordBlock
{
	uint4 Rows[64];  // DrawBindings
};
#	if defined(DCLF_D3D12_SHADOW_FRAME)
static ConstantBuffer<DCLFFrameRecordBlock> DCLFFrameRecordView = ResourceDescriptorHeap[DCLFShadowPushArena.w];
#	else
ConstantBuffer<DCLFFrameRecordBlock> DCLFFrameRecordView : register(b16, space9);
#	endif
// a_byte and a_backing are literals, or uniform.
uint DCLFFrameRecordWord(uint a_byte) { return DCLFFrameRecordView.Rows[a_byte >> 4][(a_byte >> 2) & 3u]; }

// Its ref (xy) and device address (zw).
uint4 DCLFRecordBacking(uint a_backing) { return DCLFFrameRecordView.Rows[(kDCLFRecordBackings >> 4) + 2 * a_backing]; }
#else
uint DCLFFrameRecordWord(uint a_byte) { return DeviceLoadUniform(uint, DeviceRefAdd(DCLFFrameRecordRef, a_byte)); }
uint4 DCLFRecordBacking(uint a_backing) { return DeviceLoadUniform(uint4, DeviceRefAdd(DCLFFrameRecordRef, kDCLFRecordBackings + 32 * a_backing)); }
#endif
// The null ref for 0.
DeviceRef DCLFRefFromBacking(uint a_backing, uint2 a_address)
{
	const uint4 backing = DCLFRecordBacking(a_backing);
	return DeviceRefFromVA(backing.xy, backing.zw, a_address);
}

#if !defined(__spirv__)

uint DCLFFrameTextureIndex(uint a_register) { return DCLFFrameRecordWord(kDCLFRecordTextures + 4 * a_register); }
uint DCLFFrameSamplerIndex(uint a_register) { return DCLFFrameRecordWord(kDCLFRecordSamplers + 4 * a_register); }

// For a block the pass gives by address only (DrawBindings' vertexConstants or pixelConstants).
DeviceRef DCLFFrameBlockSpan(bool a_pixel, uint a_register)
{
	const uint at = (a_pixel ? kDCLFRecordPixelConstants : kDCLFRecordVertexConstants) + 8 * a_register;
	return DCLFRefFromBacking(kDCLFBackingFrameConstants, uint2(DCLFFrameRecordWord(at), DCLFFrameRecordWord(at + 4)));
}
float4 DCLFSpanRegister(DeviceRef a_block, uint a_register)
{
	return asfloat(DeviceLoadUniform(uint4, DeviceRefAdd(a_block, 16 * a_register)));
}

// Read register by register (packoffset): the largest constant buffer.
struct DCLFRawBlock
{
	float4 r[4096];
};

#	if defined(DCLF_D3D12_SHADOW_FRAME)
// As a shadow view's layout maps them on Vulkan (ShadowLayoutRanges): PerTechnique (b0) the view block, VS_PerFrame (b12) its copy, any
// other register the zero block, by ref; SharedData (b5) and FeatureData (b6) by view. The register is a literal, so each folds to one
// push word.
DeviceRef DCLFShadowBlockRef(uint a_register)
{
	return a_register == 0 ? DCLFShadowPushViewBlocks.xy : (a_register == 12 ? DCLFShadowPushViewBlocks.zw : DCLFShadowPushArena.xy);
}
uint DCLFShadowBlockView(uint a_register) { return a_register == 5 ? DCLFShadowPushArena.z : DCLFShadowPushFeatureData.x; }
#	endif

#endif

#endif  // __DCLF_FRAME_RECORD_DEPENDENCY_HLSL__
