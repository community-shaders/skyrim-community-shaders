#ifndef __DCLF_OBJECTS_DEPENDENCY_HLSL__
#define __DCLF_OBJECTS_DEPENDENCY_HLSL__

#include "Common/DeviceRef.hlsli"

// Drawcall Limit Fix draws its permutations indirectly. The values that differ between the objects sharing one pipeline come from a
// GPU table indexed by the draw's object index, not from per-draw constant buffers, so the PerGeometry buffer is per pipeline and a
// binding record is per (material, pipeline) pair.
//
// In a header of its own because Color.hlsli reads the emissive multiplier and is included early in Lighting.hlsl.
#if defined(DCLF_BINDLESS)

// The frame record's backings, by which a stage turns a row's device address into a ref (DCLFRefFromBacking).
#	include "Common/DCLFFrameRecord.hlsli"

// The object's structure (LightingConstants.h, BindlessObject); its placement and its shading are rows of their own
// (DCLFPlacement, DCLFShadingRow, below).
struct DCLFObjectRecord
{
	// Light Limit Fix's room index and shadow bit mask, and the alpha test reference, which a D3D11 draw takes from constant buffers
	// (b3 and b11). Only read when DCLF_BINDLESS_DRAW is also defined. The record carries them either way, so the two builds share
	// one layout.
	int RoomIndex;
	uint DCLFRecordFlags;  // bit 0: Subsurface Scattering's IsBeastRace, per actor; bit 1: alpha blended (LightingConstants.h, kRecord*)
	float AlphaTestRef;
	// The specular and envmap LOD fades the pass applies (bit 4 specular, 5 envmap, 6 SSRParams.w with specular), made by the
	// draw from the frame's camera (Lighting.hlsl, DCLFFrameLighting c6-c12) while the placement's fade node has them apply
	// (DCLFLodFadeFlagsOf).
	uint DCLFLodFades;
	// Tree animation (technique 12). Per object: under DCLF_BINDLESS the PerGeometry buffer is one
	// block for the whole pipeline, and a tree's wind amplitude and clock are its own.
	// The record's own words here carry table families' references instead: xy a water object's row (Water.hlsl), z an object
	// LOD tree shape's block in the tree LOD wind buffer (DCLFTreeLodWindStartOf).
	float4 DCLFTreeParams;
	float4 DCLFWindTimers;  // xy used; zw the tree slot and its listing's generation (DCLFTreeWind)
	// Skinning: this object's bone palette rows in DCLFPalettes (three float4 rows a bone, current palette
	// at DCLFBoneOffset, the previous frame's at DCLFPreviousBoneOffset), absolute like World.
	uint DCLFBoneOffset;
	uint DCLFPreviousBoneOffset;
	uint DCLFBoneRows;
	// The object's rows of further per-object PerGeometry values in DCLFExtras: LandBlendParams, the three rows of
	// TextureProj, then ProjectedUVParams, 2 and 3.
	uint DCLFExtraOffset;
};

// The object's shading (LightingConstants.h, BindlessShading), by the same index: the frame's (FrameValues, sampled at its start).
struct DCLFShadingRow
{
	float4 MaterialData;
	float4 EmitColor;  // emissive in xyz, the per-object w of SSRParams in w
	// Advanced Skin's SkinPerGeometry (b7): the owning actor's wetness, zero for everything else. Only read when
	// DCLF_BINDLESS_DRAW is also defined (Skin.hlsli).
	float4 SkinPerGeometry;
	uint DCLFShadingWritten;  // the CPU's (which components the pass writes)
	uint SkinMaterial;        // Advanced Skin's material table row (Skin.hlsli), 0 for the disabled profile
	uint WaterMaterial;       // the water material pool's row (DCLF Features/Water/Scene), 0 for none
	uint DCLFShadingPadding;
	// T6b1a: TreeParams and WindTimers (xy) for a TreeAnim property, from its tree node as the frame has it: what a member draws with
	// until TreeWindCS's entry of its tree's listing (DCLFTreeParamsOf).
	float4 DCLFShadingTreeParams;
	float4 DCLFShadingWindTimers;
	uint4 LandscapeSeamsTextures[2];  // Weight/data views and six borrowed layer views, each descriptor index + 1.
};

// The object's placement (LightingConstants.h, BindlessPlacement), by the same index: what a move changes.
struct DCLFPlacement
{
	float4 World[3];          // row_major float3x4, absolute: the vertex stage subtracts the drawing camera's eye
	float4 PreviousWorld[3];  // likewise, against the previous eye
	// The culling's (BuildDrawsCS): the world bound (centre, radius), and the sun entry's sphere.
	float4 Bound;
	float4 SunEntry;
	// The fade node's world bound centre, and in w its LOD type plus 16 (kLodFadeHeld) when its LOD fades do not apply; w < 0
	// without one.
	float4 LodFadeNode;
	// For interleaving with ordered nodes: the nearest BSOrderedNode's world bound centre over a blended leaf, and its ordinal under it (the
	// bits of a uint) in w; 0 under none. Read by the forward sort alone (BuildDrawsCS.hlsl).
	float4 ForwardSort;
};

#	if defined(DCLF_PULLED)
// A plain indirect draw's push data (DrawPipelines.h, kPulledPush*): pushed once per draw call, so nothing in it is a draw's
// own. The draw's sequence (its first one's buffer view ref here, indexed by the draw's instance) holds its object word, its rows'
// device addresses and its geometry's buffers' refs, which the vertex stage reads (Utility.hlsl, the shadow views; Lighting.hlsl, the
// Z-prepass). The second word pair is a device address the layout reads: the shadow views' material rows. The CPU-driven
// pipeline's direct draws (DrawPipelines.h, kDirectDrawPush*: one draw a sequence) also push the draw's object word and a flag taking
// it in place of the sequence's (DCLFSequenceObjectWord); the GPU path's draws push both 0.
cbuffer DCLFPushData : register(b190)
{
	uint2 DCLFSequencesAddress : packoffset(c0.x);
	uint2 DCLFMaterialRowsAddress : packoffset(c0.z);
	uint2 DCLFVertexLayout : packoffset(c1.x);
	uint DCLFObjectWordOverride : packoffset(c1.z);
	uint DCLFDirectFlags : packoffset(c1.w);  // bit 0: kDirectFlagObjectWord; bit 1: kDirectFlagRelativeRows; bit 2: kDirectFlagDrawRecords
	uint4 DCLFRowBases : packoffset(c2);      // kDirectFlagRelativeRows: the rows' bases' refs (xy: the pipeline rows', zw: the material rows')
	uint2 DCLFAnimatedRows : packoffset(c3.x);  // kDirectFlagRelativeRows: the frame's copy of the animated material rows' ref (null: none)
	uint2 DCLFDrawRecords : packoffset(c3.z);   // kDirectFlagDrawRecords: the frame's draw buffer's ref
	uint DCLFAnimatedRowCount : packoffset(c4.x);  // kDirectFlagRelativeRows: the rows DCLFAnimatedRows holds
#		if !defined(__spirv__) && !defined(DCLF_START_INSTANCE)
	// D3D12: SV_InstanceID does not count the draw's first instance. The plain draws' command signature writes the draw's instance
	// into this word per draw instead (DrawPipelines, kDrawPushInstance; BuildDrawsCS stores it before the draw's arguments).
	// With Shader Model 6.8 (DCLF_START_INSTANCE) the vertex stage adds SV_StartInstanceLocation instead (DCLF_START_INSTANCE_ADD).
	uint DCLFInstanceWord : packoffset(c5.w);
#		endif
};

// The object word (below), set by the stage's main from the draw's sequence (the vertex stage) or its vertex stage's output
// (the pixel stage) before anything reads it.
static uint DCLFObjectWord;
#		define DCLFObjectIndex (DCLFObjectWord & 0x03FFFFFFu)
#		define DCLFLocalShadowMask ((DCLFObjectWord >> 26) & 0xFu)
#		define DCLFSunMiss ((DCLFObjectWord & 0x80000000u) != 0)
#	else
// The indirect draw's push data (DrawPipelines.h, kDrawPushWords): its sequence's bytes 4-99 (Records.h, DrawSequence), one
// Constant argument. The first four words are its rows' device addresses (the pipeline row's, then the material row's), which the
// pipeline layout consumes to resolve this draw's buffers and descriptors; then the object word and the geometry's two vertex
// buffer views (ref, size, stride), which the vertex stage pulls its attributes through (DCLF_PULLED_VERTICES:
// no DCLF pipeline has input assembly). The words after them (a pad, the rows' other blocks' addresses) only the layout reads, so they
// are not declared. No vector straddles a register, so every member sits where the words are.
cbuffer DCLFPushData : register(b190)
{
	uint2 DCLFPipelineRowAddress : packoffset(c0.x);
	uint2 DCLFMaterialRowAddress : packoffset(c0.z);
	uint DCLFObjectWord : packoffset(c1.x);
	uint3 DCLFVertexBuffer : packoffset(c1.y);  // buffer view ref, size (unread)
	uint DCLFVertexStride : packoffset(c2.x);
	uint3 DCLFStreamBuffer : packoffset(c2.y);  // slot 1: a face shape's positions, else slot 0 again
	uint DCLFStreamStride : packoffset(c3.x);
};

// The object word (Records.h): the object's index in bits 0-25; the local shadow lights BuildDrawsCS selected for the draw
// in bits 26-29 (Light Limit Fix's ShadowBitMask, whose lights are shadow mask channels 0-3); and in the top bit
// kObjectSunMiss, which BuildDrawsCS sets on a pass carrying the sun's bits whose bound meets none of this frame's cascades.
static const uint DCLFObjectIndex = DCLFObjectWord & 0x03FFFFFFu;
static const uint DCLFLocalShadowMask = (DCLFObjectWord >> 26) & 0xFu;
static const bool DCLFSunMiss = (DCLFObjectWord & 0x80000000u) != 0;
#	endif

// The object rows, by the draw's object index. A structured buffer, because a per-draw constant buffer address reads no faster on
// NVIDIA (dclf-architecture.md, "Object rows").
StructuredBuffer<DCLFObjectRecord> DCLFObjects : register(t127);
// The placement rows, by the same index (IndirectDraws: kPlacementBufferRegister).
StructuredBuffer<DCLFPlacement> DCLFPlacements : register(t123);
// The frame's bone palettes (IndirectDraws: kPaletteBufferRegister; FrameValues): a skinned object's block holds its
// current palette, then the previous frame's (DCLFBoneOffset, DCLFPreviousBoneOffset).
StructuredBuffer<float4> DCLFPalettes : register(t122);
// The per-object extras rows (IndirectDraws: kExtrasBufferRegister), at DCLFExtraOffset.
StructuredBuffer<float4> DCLFExtras : register(t126);
// The frame's shading rows (IndirectDraws: kShadingBufferRegister; FrameValues), by the object index: both stages (the vertex stage's
// for a tree's wind until its entry, T6b1a).
StructuredBuffer<DCLFShadingRow> DCLFShading : register(t121);
// The trees' wind (IndirectDraws: kTreeWindRegister; TreeWindCS.hlsl): three rows an entry, TreeParams, WindTimers and the
// listing's generation (x), the
// nodeless entry first and tree slot s at entry s + 1, as the compute queue made them the frame before (it writes this
// frame's into the other buffer). An entry is the object's only for the tree listing its record names (DCLFWindTimers.zw:
// the tree slot and that listing's generation, never 0); otherwise the record's own values, those it joined with, are drawn.
StructuredBuffer<float4> DCLFTreeWind : register(t124);

#	if defined(DCLF_PULLED) || defined(DCLF_PULLED_VERTICES)
// Every DCLF vertex stage pulls its attributes (no DCLF pipeline has input assembly): the pulled builds (DCLF_PULLED) through
// their sequence, the device-generated draws' (DCLF_PULLED_VERTICES) through their push data. The decoders (DCLFDrawVertexLayout,
// DCLFStream, DCLFAttribute, DCLFPull*) are their own header's, which binds nothing.
#		include "Common/DCLFVertexPull.hlsli"
#		if defined(DCLF_PULLED)
// A pulled draw's own (its vertex stage reads them from its sequence, DCLF_PULLED above).
static const uint kDCLFSequenceStride = 136;  // BuildDrawsCS's DrawSequence

// A pulled draw's sequence, by its instance: the vertex stage's SV_InstanceID, or the pixel stage's flat copy of it.
// An indirect run's draw (kDirectFlagDrawRecords; Direct/Recorder.h, IndirectDraw): its instance names its record in the frame's draw
// buffer, which holds its sequence's index and its object word (DCLFSequenceObjectWord, after this).
static uint DCLFDrawRecordWord;
DeviceRef DCLFDrawSequence(uint a_instance)
{
#		if !defined(__spirv__) && !defined(DCLF_START_INSTANCE)
	a_instance += DCLFInstanceWord;  // D3D12: the draw's instance from its push word (DCLFPushData)
#		endif
	if ((DCLFDirectFlags & 4u) != 0) {
		const uint2 record = DeviceLoad(uint2, DeviceRefAdd(DCLFDrawRecords, a_instance * 32 + 24), 4);
		DCLFDrawRecordWord = record.y;
		return DeviceRefAdd(DCLFSequencesAddress, record.x * kDCLFSequenceStride);
	}
	return DeviceRefAdd(DCLFSequencesAddress, a_instance * kDCLFSequenceStride);
}
// A pulled draw's object word (DrawSequence::objectIndex, byte 20): a direct draw's pushed one (its per-frame bits the CPU's; the
// resident sequence's are 0), else its sequence's.
uint DCLFSequenceObjectWord(DeviceRef a_sequence)
{
	if ((DCLFDirectFlags & 4u) != 0)
		return DCLFDrawRecordWord;
	return (DCLFDirectFlags & 1u) != 0 ? DCLFObjectWordOverride : DeviceLoad(uint, DeviceRefAdd(a_sequence, 20));
}

// A pulled draw's rows as refs (xy the pipeline row's, zw the material row's), from DrawSequence bytes 4-19: the pipeline row's device
// address, then the material row's, which the frame record's backings turn into refs (DCLFRefFromBacking, DCLFMaterialRowRef). A
// direct draw with kDirectFlagRelativeRows holds offsets from the rows' bases its list pushes (DCLFRowBases, refs): the CPU pipeline's
// resident sequences then outlive the payload's row versions (Snapshot/SceneLists). The GPU path's draws push 0 and hold addresses.
uint4 DCLFSequenceRows(DeviceRef a_sequence)
{
	const uint4 rows = DeviceLoad(uint4, DeviceRefAdd(a_sequence, 4));
	if ((DCLFDirectFlags & 2u) != 0) {
		// An offset is under 4 GiB: its low word.
		const DeviceRef pipelineRow = DeviceRefAdd(DCLFRowBases.xy, rows.x);
		DeviceRef materialRow = DeviceRefAdd(DCLFRowBases.zw, rows.z);
		// A row a frame patch writes (its header's animatedRow, MaterialRowHeader word 0 at byte 768) is drawn from its row of the
		// frame's copy, as BuildDrawsCS's MaterialRowAddress points the GPU path's draws (kMaterialRowBytes 1024 a row). A row past
		// the copy's count has no copy this frame and draws the installed row. The no-row value 0xFFFFFFFF is past every count, and a
		// null copy pushes count 0, so one unsigned compare covers all three.
		const uint animatedRow = DeviceLoad(uint, DeviceRefAdd(materialRow, 768), 4);
		if (animatedRow < DCLFAnimatedRowCount)
			materialRow = DeviceRefAdd(DCLFAnimatedRows, animatedRow * 1024);
		return uint4(pipelineRow, materialRow);
	}
	return uint4(DCLFRefFromBacking(kDCLFBackingPipelineRows, rows.xy), DCLFMaterialRowRef(rows.zw));
}
// A shadow sequence's: its key slot's vertex layout (no address), then its material row's ref (relative as DCLFSequenceRows', else a
// device address into the shadow rows).
uint4 DCLFSequenceShadowRows(DeviceRef a_sequence)
{
	const uint4 rows = DeviceLoad(uint4, DeviceRefAdd(a_sequence, 4));
	const DeviceRef materialRow = (DCLFDirectFlags & 2u) != 0 ? DeviceRefAdd(DCLFRowBases.zw, rows.z) : DCLFRefFromBacking(kDCLFBackingShadowRows, rows.zw);
	return uint4(rows.xy, materialRow);
}
#		endif

#		if defined(DCLF_PULLED_VERTICES)
// The draw's vertex layout, from its pipeline row (DrawPipelines.h, PipelineRowHeader::vertexLayout, at kPipelineRowHeader + 56;
// DCLFPipelineVertexLayout's read in a pulled build), whose device address is the draw's push data's.
uint2 DCLFPushedVertexLayout()
{
	return DeviceLoad(uint2, DeviceRefAdd(DCLFRefFromBacking(kDCLFBackingPipelineRows, DCLFPipelineRowAddress), 1536 + 56), 8);
}
#		endif
#	endif  // DCLF_PULLED || DCLF_PULLED_VERTICES

#	if defined(DCLF_PULLED)
// The draw's rows (DrawPipelines.h, kMaterialRow*, kPipelineRow*), for a pulled Lighting stage: the material row's PerMaterial
// block (b1), textures and samplers, and the pipeline row's PerTechnique (b0), PerGeometry template (b2) and permutation (b4)
// blocks and its shadow mask (t14, s14), which a device-generated draw's layout would map from the rows' addresses in the
// draw's push data. A pulled build reads them itself, from the rows its sequence names (ShaderPrograms.cpp,
// PulledLightingSource, which turns Lighting.hlsl's declarations of them into these reads; Permutation.hlsli, DCLF_PULLED_ROWS).
static DeviceRef DCLFMaterialRowAddress;  // refs
static DeviceRef DCLFPipelineRowAddress;
static const uint kDCLFMaterialRowHeader = 768;
static const uint kDCLFPipelineRowHeader = 1536;
static const uint kDCLFPermutationBlock = 1280;  // one block, both stages
// The reflection view's bit in a view's bits (Features/Reflection/Reflection.h, kViewReflection; the frame lighting block's c14.x).
static const uint kDCLFViewReflection = 1u << 7;
#		if defined(VSHADER)
static const uint kDCLFMaterialBlock = 0;
static const uint kDCLFTechniqueBlock = 0;
static const uint kDCLFGeometryBlock = 512;
#		else
static const uint kDCLFMaterialBlock = 256;
static const uint kDCLFTechniqueBlock = 256;
static const uint kDCLFGeometryBlock = 768;
#		endif
#		if defined(DCLF_DEPTH_TEX) && defined(PSHADER)
// The Z-prepass's alpha-tested pixel stage (DCLF_DEPTH_TEX): the diffuse texture's and sampler's heap indices, which its vertex stage
// read from the material row and passes as a flat attribute. Its sample then does not wait on the row's loads.
static uint2 DCLFDepthTexIndices;
#		endif
// How a material texture's or sampler's heap index is marked: non-uniform, as a wave can hold lanes of several draws, unless the stage
// shades one draw of the wave at a time (DCLF_KEYED_DRAWS, ShaderPrograms.cpp).
#		if defined(DCLF_KEYED_DRAWS)
#			define DCLF_ROW_INDEX(a_index) (a_index)
#		else
#			define DCLF_ROW_INDEX(a_index) NonUniformResourceIndex(a_index)
#		endif
uint DCLFMaterialTextureIndex(uint a_register)
{
#		if defined(DCLF_DEPTH_TEX) && defined(PSHADER)
	if (a_register == 0)
		return DCLFDepthTexIndices.x;
#		endif
	// MaterialRowHeader: four words (the animated row, reserved), textures[16], samplers[16], features (TruePBR's t80-t91: Manifest.cpp).
	const uint slot = a_register >= 80 ? 32 + (a_register - 80) : a_register;
	const uint index = DeviceLoad(uint, DeviceRefAdd(DCLFMaterialRowAddress, kDCLFMaterialRowHeader + 16 + 4 * slot), 4);
	return index;
}
uint DCLFMaterialSamplerIndex(uint a_register)
{
#		if defined(DCLF_DEPTH_TEX) && defined(PSHADER)
	if (a_register == 0)
		return DCLFDepthTexIndices.y;
#		endif
	const uint index = DeviceLoad(uint, DeviceRefAdd(DCLFMaterialRowAddress, kDCLFMaterialRowHeader + 80 + 4 * a_register), 4);
	return index;
}
// PipelineRowHeader: six reserved addresses, the shadow mask's texture and sampler, the vertex layout.
uint DCLFPipelineTextureIndex() { return DeviceLoad(uint, DeviceRefAdd(DCLFPipelineRowAddress, kDCLFPipelineRowHeader + 48), 4); }
uint DCLFPipelineSamplerIndex() { return DeviceLoad(uint, DeviceRefAdd(DCLFPipelineRowAddress, kDCLFPipelineRowHeader + 52), 4); }
uint2 DCLFPipelineVertexLayout() { return DeviceLoad(uint2, DeviceRefAdd(DCLFPipelineRowAddress, kDCLFPipelineRowHeader + 56), 8); }
float4 DCLFRowFloat4(DeviceRef a_row, uint a_offset) { return asfloat(DeviceLoad(uint4, DeviceRefAdd(a_row, a_offset), 4)); }
float3 DCLFRowFloat3(DeviceRef a_row, uint a_offset) { return asfloat(DeviceLoad(uint3, DeviceRefAdd(a_row, a_offset), 4)); }
float2 DCLFRowFloat2(DeviceRef a_row, uint a_offset) { return asfloat(DeviceLoad(uint2, DeviceRefAdd(a_row, a_offset), 4)); }
float DCLFRowFloat(DeviceRef a_row, uint a_offset) { return asfloat(DeviceLoad(uint, DeviceRefAdd(a_row, a_offset), 4)); }
uint DCLFRowUint(DeviceRef a_row, uint a_offset) { return DeviceLoad(uint, DeviceRefAdd(a_row, a_offset), 4); }
// The permutation block's runtime descriptors (Permutation::VertexShaderDescriptor, PixelShaderDescriptor). DCLF compiles a pulled
// stage for its pipeline key's values (ShaderPrograms.cpp, DCLF_RUNTIME_VS_DESCRIPTOR and DCLF_RUNTIME_PS_DESCRIPTOR), so the
// compiler folds the permutation branches away. Without the define, the stage reads the pipeline row's word.
uint DCLFPermutationVertexDescriptor()
{
#		if defined(DCLF_RUNTIME_VS_DESCRIPTOR)
	return DCLF_RUNTIME_VS_DESCRIPTOR;
#		else
	return DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock);
#		endif
}
uint DCLFPermutationPixelDescriptor()
{
#		if defined(DCLF_RUNTIME_PS_DESCRIPTOR)
	return DCLF_RUNTIME_PS_DESCRIPTOR;
#		else
	return DCLFRowUint(DCLFPipelineRowAddress, kDCLFPermutationBlock + 4);
#		endif
}
// A row_major matrix: a register per row.
float3x4 DCLFRowFloat3x4(DeviceRef a_row, uint a_offset)
{
	return float3x4(DCLFRowFloat4(a_row, a_offset), DCLFRowFloat4(a_row, a_offset + 16), DCLFRowFloat4(a_row, a_offset + 32));
}
float4x4 DCLFRowFloat4x4(DeviceRef a_row, uint a_offset)
{
	return float4x4(DCLFRowFloat4(a_row, a_offset), DCLFRowFloat4(a_row, a_offset + 16), DCLFRowFloat4(a_row, a_offset + 32), DCLFRowFloat4(a_row, a_offset + 48));
}
float3x3 DCLFRowFloat3x3(DeviceRef a_row, uint a_offset)
{
	return float3x3(DCLFRowFloat3(a_row, a_offset), DCLFRowFloat3(a_row, a_offset + 16), DCLFRowFloat3(a_row, a_offset + 32));
}
#	endif  // DCLF_PULLED
static const uint kDCLFNodelessTree = 0xFFFFFFFEu;

// The draw's LOD fade word (LightingDescriptors.h): its fade node's LOD type (bits 0-3) and the fades its pass applies, while
// the node has them apply (LodFadesApply); 0 when nothing fades and MaterialData's fades are the property's.
uint DCLFLodFadeFlagsFrom(StructuredBuffer<DCLFObjectRecord> a_objects, StructuredBuffer<DCLFPlacement> a_placements, uint a_object)
{
	const uint fades = a_objects[a_object].DCLFLodFades;
	const float node = a_placements[a_object].LodFadeNode.w;
	return fades != 0 && node >= 0.0f && node < 16.0f ? fades | (uint(node) & 0xFu) : 0u;
}
uint DCLFLodFadeFlagsOf(uint a_object) { return DCLFLodFadeFlagsFrom(DCLFObjects, DCLFPlacements, a_object); }

bool DCLFTreeWindEntry(uint a_object, out uint a_entry)
{
	const float4 joined = DCLFObjects[a_object].DCLFWindTimers;
	const uint slot = asuint(joined.z);
	a_entry = slot == kDCLFNodelessTree ? 0u : slot + 1u;
	return asuint(joined.w) != 0u && asuint(DCLFTreeWind[a_entry * 3u + 2u].x) == asuint(joined.w);
}

// Tree Wind's object LOD tree shapes (Features/TreeWind/TreeLodWind.cpp, kLodRecordWord): the record's word 6 is the shape's header
// row in the tree LOD wind buffer (Lighting.hlsl, DCLFTreeLodWind at t99), 0 for every other object.
uint DCLFTreeLodWindStartOf(uint a_object)
{
	return asuint(DCLFObjects[a_object].DCLFTreeParams.z);
}

float4 DCLFTreeParamsOf(uint a_object)
{
	uint entry;
	return DCLFTreeWindEntry(a_object, entry) ? DCLFTreeWind[entry * 3u] : DCLFShading[a_object].DCLFShadingTreeParams;
}

float2 DCLFWindTimersOf(uint a_object)
{
	uint entry;
	return DCLFTreeWindEntry(a_object, entry) ? DCLFTreeWind[entry * 3u + 1u].xy : DCLFShading[a_object].DCLFShadingWindTimers.xy;
}

// CS_DCLF_BILLBOARDS (Billboards.h): a billboard's effect record (LightingConstants.h, kRecordEffectBillboard: bit 4, its node's face mode
// in bits 5-7). Its placement row holds what no cull writes: World the leaf's unturned world (the node's base times the leaf's transform
// relative to the node), PreviousWorld's rotation part the base rotation R0 (the node's parent's world rotation times its local),
// PreviousWorld[0].w the leaf's world bound radius, Bound.xyz the node's translation (the pivot).
static const uint kDCLFRecordEffectBillboard = 1u << 4;

// A decal's draw (LightingConstants.h, kRecordDecalNudge: bit 8): its clip position moved toward the eye by kDCLFDecalDepthNudge of the
// depth range, on top of the engine's decal depth bias, which is pipeline state and covers grazing views with its slope term. Where the
// engine's bias is none (interiors' modes 7 and 11) the decal sits on its host by an exact depth tie, which DCLF's two vertex
// modules (the host's pulled Z-prepass, the decal's colour draw) do not keep to the bit. 2^-20: 16 steps of a D24 depth.
// That is too little up close and far from the origin, where a decal and its host can sit several float steps apart: the census
// (CS_DCLF_PRECISION_CENSUS) measured 1.5 steps lost per object, so a pair can differ by 4 once each is rounded. The nudge is at least that
// distance, in world units, along the view. Depth is about 1 - near / w, so a distance d is near * d / w of clip z. a_near is the view's
// near plane.
static const uint kDCLFRecordDecalNudge = 1u << 8;
static const float kDCLFDecalDepthNudge = 1.0 / 1048576.0;
static const float kDCLFDecalFloatSteps = 4.0;
float4 DCLFDecalNudged(float4 a_position, uint a_object, float a_near)
{
	if (!(DCLFObjects[a_object].DCLFRecordFlags & kDCLFRecordDecalNudge))
		return a_position;
	const DCLFPlacement placement = DCLFPlacements[a_object];
	const float largest = max(abs(placement.World[0].w), max(abs(placement.World[1].w), abs(placement.World[2].w)));
	// The float step at that size: its exponent alone, less the 23 mantissa bits.
	const float floatStep = asfloat(asuint(largest) & 0x7F800000u) / 8388608.0;
	precise float offset = max(kDCLFDecalDepthNudge * a_position.w, a_near * kDCLFDecalFloatSteps * floatStep / max(a_position.w, a_near));
	precise float4 position = a_position;
	position.z -= offset;
	return position;
}

// The node's world rotation as NiBillboardNode::OnVisible makes it for a camera (0x140d3e650: R0 times the turn its face mode makes from
// the camera's axes, the base rotation dropped for BSROTATE_ABOUT_UP), a_forward, a_up and a_right the camera's world axes and a_eye its
// position. The constants are the engine's (Billboards.cpp, whose Orient is this function's CPU twin for the observer).
float3x3 DCLFBillboardRotation(float3x3 a_base, float3 a_pivot, uint a_mode, float3 a_forward, float3 a_up, float3 a_right, float3 a_eye)
{
	const float kShort = asfloat(0x358637bdu), kNear = asfloat(0x3a83126fu), kAligned = asfloat(0x3f7fffefu), kPi = asfloat(0x40490fdbu),
				kFlat = asfloat(0x2b8cbcccu);
	float3x3 m = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);
	float3x3 base = a_base;
	float3 toward = -a_forward, up = a_up, right = a_right;
	bool turned = true;
	if (a_mode == 3 || a_mode == 4) {
		// FUN_140d3f240: the axes turned by the rotation taking -forward onto the direction from the pivot to the camera; none within
		// kNear (squared) of the pivot.
		float3 d = a_eye - a_pivot;
		const float lengthSq = d.y * d.y + d.x * d.x + d.z * d.z;
		if (lengthSq < kNear) {
			turned = false;
		} else {
			const float length = sqrt(lengthSq);
			d = length <= kShort ? float3(0, 0, 0) : d * (1.0 / length);
			const float cosine = dot(toward, d);
			if (cosine < kAligned) {
				const float angle = -1.0 < cosine ? (1.0 <= cosine ? 0.0 : acos(cosine)) : kPi;
				float3 n = float3(toward.z * d.y - toward.y * d.z, toward.x * d.z - toward.z * d.x, toward.y * d.x - toward.x * d.y);
				const float nLength = sqrt(n.y * n.y + n.x * n.x + n.z * n.z);
				n = nLength <= kShort ? float3(0, 0, 0) : n * (1.0 / nLength);
				float s, c;
				sincos(angle, s, c);
				const float k = 1.0 - c;
				const float xy = n.y * n.x * k, xz = n.z * n.x * k, yz = n.z * n.y * k;
				const float3x3 q = float3x3(n.x * n.x * k + c, n.z * s + xy, xz - n.y * s,
					xy - n.z * s, n.y * n.y * k + c, n.x * s + yz,
					n.y * s + xz, yz - n.x * s, n.z * n.z * k + c);
				toward = d;
				up = mul(q, up);
				right = mul(q, right);
			}
		}
	}
	// The axes in the base frame (R0's transpose times them).
	const float3 a = mul(toward, base), u = mul(up, base), r = mul(right, base);
	if (!turned) {
	} else if (a_mode == 0 || a_mode == 3) {
		// ALWAYS_FACE_CAMERA, ALWAYS_FACE_CENTER: about the toward axis until the right axis has no base-frame y.
		const float length = sqrt(r.y * r.y + u.y * u.y);
		float3 x, y;
		if (length <= kShort) {
			x = -r;
			y = -u;
		} else {
			const float inverse = 1.0 / length;
			const float c = u.y * inverse, s = -(r.y * inverse);
			x = r * c + u * s;
			y = u * c - r * s;
		}
		m = float3x3(x.x, y.x, a.x, x.y, y.y, a.y, x.z, y.z, a.z);
	} else if (a_mode == 2 || a_mode == 4) {
		// RIGID_FACE_CAMERA, RIGID_FACE_CENTER: the camera's axes exactly.
		m = float3x3(r.x, u.x, a.x, r.y, u.y, a.y, r.z, u.z, a.z);
	} else if (a_mode == 1) {
		// ROTATE_ABOUT_UP: about the base's y toward the camera.
		const float3 d = mul(a_eye - a_pivot, base);
		const float length = sqrt(d.z * d.z + d.x * d.x);
		if (kFlat <= length) {
			const float inverse = 1.0 / length;
			m = float3x3(d.z * inverse, 0, d.x * inverse, 0, 1, 0, -(d.x * inverse), 0, d.z * inverse);
		}
	} else if (a_mode == 5) {
		// BSROTATE_ABOUT_UP: the base rotation dropped, about the world's z toward the camera.
		base = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);
		const float2 d = a_eye.xy - a_pivot.xy;
		const float length = sqrt(d.y * d.y + d.x * d.x);
		if (kFlat <= length) {
			const float inverse = 1.0 / length;
			m = float3x3(-(d.y * inverse), d.x * inverse, 0, d.x * inverse, d.y * inverse, 0, 0, 0, 1);
		}
	}
	return mul(base, m);
}

// A billboard's world for a camera: its unturned world (World: the node's base times the leaf's transform relative to it) turned about the
// pivot by G = the node's turned rotation (DCLFBillboardRotation) times R0's transpose (the base rotation undone); relative to a_eye.
// The translation takes both differences first, so it never holds an absolute position. Precise here, as precise does not reach into a
// called function. a_mode is the node's face mode.
float3x4 DCLFBillboardWorldOfMode(uint a_object, uint a_mode, float3 a_forward, float3 a_up, float3 a_right, float3 a_eye)
{
	const DCLFPlacement placement = DCLFPlacements[a_object];
	const float3x3 base = float3x3(placement.PreviousWorld[0].xyz, placement.PreviousWorld[1].xyz, placement.PreviousWorld[2].xyz);
	const float3 pivot = placement.Bound.xyz;
	const uint mode = a_mode;
	precise float3x3 g = mul(DCLFBillboardRotation(base, pivot, mode, a_forward, a_up, a_right, a_eye), transpose(base));
	const float3x4 unturned = float3x4(placement.World[0], placement.World[1], placement.World[2]);
	precise float3x3 rotation = mul(g, (float3x3)unturned);
	precise float3 translation = mul(g, float3(unturned[0].w, unturned[1].w, unturned[2].w) - pivot) + (pivot - a_eye);
	return float3x4(float4(rotation[0], translation.x), float4(rotation[1], translation.y), float4(rotation[2], translation.z));
}

// An effect billboard's world: the mode is its record's (bits 5-7).
float3x4 DCLFBillboardWorld(uint a_object, float3 a_forward, float3 a_up, float3 a_right, float3 a_eye)
{
	return DCLFBillboardWorldOfMode(a_object, (DCLFObjects[a_object].DCLFRecordFlags >> 5) & 7u, a_forward, a_up, a_right, a_eye);
}

// The world bound radius of an object (Community Shaders' EffectRadius: the geometry's world bound radius): a billboard's Bound covers it
// in every orientation, so its own radius is PreviousWorld[0].w.
float DCLFWorldBoundRadius(uint a_object)
{
	const DCLFPlacement placement = DCLFPlacements[a_object];
	return (DCLFObjects[a_object].DCLFRecordFlags & kDCLFRecordEffectBillboard) ? placement.PreviousWorld[0].w : placement.Bound.w;
}

// FadeStateCS's rows (Records.h, FadeNodeState and FadeRootStatic), the frame record's t120 and t119 (DrawPipelines.h,
// kFadeStatesRegister, kFadeRootsRegister): the states the frame's builds read, and the roots' static rows.
struct DCLFFadeNodeState
{
	uint Flags;
	float CurrentFade;
	float SnapRadius;
	int LastVisible;
	float AmountFade;
	float Metric;
	float PreviousMetric;
	float Blend;
	uint Levels;
	uint Generation;
	uint Verdict;
	uint Frame;
};
struct DCLFFadeRootStatic
{
	DCLFFadeNodeState Initial;
	float Radius;
	float FadeAmount;
	float NearDistance;
	float FarDistance;
	uint Object;
	uint Bits;
	float LodScale;
	uint Generation;
};
// What GetRenderPasses and SetupGeometry put on a pass's alpha (MaterialData.z): the property's alpha times its fade node's
// currentFade, and for a LOD cross-fade's copy (the draw's object word bit 30: BuildDrawsCS, kObjectCrossfadeCopy) the
// cross-fade factor (+0x14C) instead. Read from the object's fade root (DCLFRecordFlags bits 9-31, its slot + 1) in
// FadeStateCS's state, else (a generation it has not updated yet) its seed, else its row's, the row read as 0 when no fade update has
// reached the node (BuildDrawsCS's SeedState); 1 without a root, or with a row the frame does not hold (generation 0: none bound, or freed).
float DCLFAlphaFadeFrom(StructuredBuffer<DCLFObjectRecord> a_objects, StructuredBuffer<DCLFFadeRootStatic> a_roots, StructuredBuffer<DCLFFadeNodeState> a_states,
	StructuredBuffer<DCLFFadeRootStatic> a_seeds, uint a_object, bool a_copy)
{
	const uint root = a_objects[a_object].DCLFRecordFlags >> 9;
	if (root == 0)
		return 1;
	const DCLFFadeRootStatic row = a_roots[root - 1];
	if (row.Generation == 0)
		return 1;
	DCLFFadeNodeState state = a_states[root - 1];
	if (state.Generation != row.Generation) {
		state = row.Initial;
		uint seeds, stride;
		a_seeds.GetDimensions(seeds, stride);
		const uint at = 2u * (root - 1) + ((row.Bits & (1u << 23)) != 0u ? 1u : 0u);  // FadeSeedRow (kFadeRootSeedOdd)
		if (at < seeds && a_seeds[at].Generation == row.Generation)
			state = a_seeds[at].Initial;
		else if (state.CurrentFade >= 1 && (state.Flags & ((1u << 14) | (1u << 15))) == 0)  // kFadeFlagFadedIn, kFadeFlagSettled
			state.CurrentFade = 0;
	}
	return a_copy ? state.Blend : state.CurrentFade;
}

// The frame's LOD fade inputs (LightingDescriptors.h, LodFadeFrame; Lighting.hlsl's DCLFFrameLighting c6-c13): what BSFadeNode::OnVisible's
// fade value and GetRenderPasses' fade read. One a frame (FrameGlobals), the main camera's in every view.
struct DCLFLodFadeFrameData
{
	float4 Eye;          // the main camera's world position, its lodAdjust in w
	float4 Thresholds;   // specular start and end, envmap start and end
	float4 Metric;       // metric scale, default scale, the override metric, 1 when overridden
	float4 Divisors[4];  // per LOD type
	float4 State;        // x: 1 when the engine updates the metric at all (else the property's fades stand)
};
// The fade node's LOD metric under the frame's camera (FUN_14147b110's +0x144): the distance to its bound centre, scaled by
// lodAdjust over its LOD type's divisor (the default scale when that is not positive), times the metric scale.
float DCLFLodMetric(DCLFLodFadeFrameData a_frame, float3 a_node, uint a_type)
{
	if (a_frame.Metric.w != 0)
		return a_frame.Metric.z;
	const float divisor = a_frame.Divisors[a_type >> 2][a_type & 3];
	const float scale = divisor > 0 ? a_frame.Eye.w / divisor : a_frame.Metric.y;
	return length(a_node - a_frame.Eye.xyz) * scale * a_frame.Metric.x;
}
// GetRenderPasses' fade at a metric (FUN_14147c470): 1 up to the start, 0 past the end, where the engine drops the feature.
float DCLFLodFadeAt(float a_metric, float a_start, float a_end)
{
	if (a_end < a_metric)
		return 0;
	if (a_metric <= a_start)
		return 1;
	return saturate((a_metric - a_end) / (a_start - a_end));
}

// An object's pixel-stage values for the frame (Features/Fades' PixelRowsCS, once a frame first in the depth segment; the pixel stages'
// DCLFPixelObjects, t116): what Lighting.hlsl's pixel stages computed per pixel from the object's rows, its LOD fade and its fade root,
// which are the draw's. MaterialData with the LOD fades and the alpha fade applied (z: the alpha with currentFade), EmitColor with
// SSRParams.w (only its w is per object), a LOD cross-fade copy's alpha (z with the cross-fade factor) and the alpha test's reference.
struct DCLFPixelObjectRow
{
	float4 MaterialData;
	float4 EmitColorSSR;
	float CopyAlpha;
	float AlphaTestRef;
	float2 Padding;
};
DCLFPixelObjectRow DCLFPixelObjectRowOf(StructuredBuffer<DCLFObjectRecord> a_objects, StructuredBuffer<DCLFShadingRow> a_shading,
	StructuredBuffer<DCLFPlacement> a_placements, StructuredBuffer<DCLFFadeRootStatic> a_roots, StructuredBuffer<DCLFFadeNodeState> a_states,
	StructuredBuffer<DCLFFadeRootStatic> a_seeds, DCLFLodFadeFrameData a_frame, uint a_object)
{
	const DCLFShadingRow shading = a_shading[a_object];
	const uint fades = a_frame.State.x != 0 ? DCLFLodFadeFlagsFrom(a_objects, a_placements, a_object) : 0u;
	const float metric = fades ? DCLFLodMetric(a_frame, a_placements[a_object].LodFadeNode.xyz, fades & 0xF) : 0;
	const float specular = DCLFLodFadeAt(metric, a_frame.Thresholds.x, a_frame.Thresholds.y);
	DCLFPixelObjectRow row;
	row.MaterialData.x = (fades & (1u << 5)) ? DCLFLodFadeAt(metric, a_frame.Thresholds.z, a_frame.Thresholds.w) : shading.MaterialData.x;
	row.MaterialData.y = (fades & (1u << 4)) ? specular : shading.MaterialData.y;
	row.MaterialData.z = shading.MaterialData.z * DCLFAlphaFadeFrom(a_objects, a_roots, a_states, a_seeds, a_object, false);
	row.MaterialData.w = shading.MaterialData.w;
	row.EmitColorSSR = float4(shading.EmitColor.xyz, (fades & (1u << 4)) ? ((fades & (1u << 6)) ? specular : 0) : shading.EmitColor.w);
	row.CopyAlpha = shading.MaterialData.z * DCLFAlphaFadeFrom(a_objects, a_roots, a_states, a_seeds, a_object, true);
	// The engine's reference is the threshold times the property's alpha, which carries the fade (FUN_14150bae0: int(threshold * alpha)
	// / 255), so a fading cut-out keeps its shape while its alpha drops.
	row.AlphaTestRef = floor(round(a_objects[a_object].AlphaTestRef * 255.0) * row.MaterialData.z) / 255.0;
	row.Padding = 0;
	return row;
}

#	if defined(PSHADER)
// The pixel stages' (Effect.hlsl's PropertyColor.w; Lighting.hlsl's through DCLFPixelObjects): the vertex stages bind no t116-t120.
// The frame record's t120 and t119 (DrawPipelines.h, kFadeStatesRegister, kFadeRootsRegister): the states the frame's builds read,
// and the roots' static rows.
StructuredBuffer<DCLFFadeNodeState> DCLFFadeStates : register(t120);
StructuredBuffer<DCLFFadeRootStatic> DCLFFadeRoots : register(t119);
// The fade roots' seeds (Features/Fades' "fade-seeds" pool, two rows a root slot: FadeSeedRow): a root's state, the node as the frame's
// start had it, until FadeStateCS's first update of its generation reaches t120 (BuildDrawsCS's SeedState). Unbound: none.
StructuredBuffer<DCLFFadeRootStatic> DCLFFadeSeeds : register(t117);
float DCLFAlphaFade(uint a_object, bool a_copy)
{
	return DCLFAlphaFadeFrom(DCLFObjects, DCLFFadeRoots, DCLFFadeStates, DCLFFadeSeeds, a_object, a_copy);
}
// The frame's object rows (DCLFPixelObjectRow; DrawPipelines.h, kPixelObjectsRegister): a frame binding of Features/Fades' pool.
StructuredBuffer<DCLFPixelObjectRow> DCLFPixelObjects : register(t116);
#	endif  // PSHADER

#endif  // DCLF_BINDLESS
#endif  // __DCLF_OBJECTS_DEPENDENCY_HLSL__
