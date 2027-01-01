#ifndef __DCLF_OBJECTS_DEPENDENCY_HLSL__
#define __DCLF_OBJECTS_DEPENDENCY_HLSL__

#include "Common/DeviceRef.hlsli"

// The values that differ between the objects of one pipeline, in tables indexed by the draw's object index. A header of its own because
// Color.hlsli reads the emissive multiplier and is included early in Lighting.hlsl.
#if defined(DCLF_BINDLESS)

#	include "Common/DCLFFrameRecord.hlsli"

// LightingConstants.h, BindlessObject.
struct DCLFObjectRecord
{
	// Light Limit Fix's room index, and the alpha test reference, which an engine draw takes from constant buffers (b3 and b11).
	int RoomIndex;
	uint DCLFRecordFlags;  // kDCLFRecord* bits, by the kind of draw
	float AlphaTestRef;
	// The LOD fades the pass applies (bit 4 specular, 5 envmap, 6 SSRParams.w with specular), while the placement's fade node has them apply
	// (DCLFLodFadeFlagsFrom).
	uint DCLFLodFades;
	// Tree animation (technique 12). Other families' records carry references here instead: xy a water object's row (Water.hlsl), z an
	// object LOD tree shape's block in the tree LOD wind buffer (DCLFTreeLodWindStartOf).
	float4 DCLFTreeParams;
	float4 DCLFWindTimers;  // xy used; zw the tree slot and its listing's generation (DCLFTreeWind)
	// The bone palette rows in DCLFPalettes (three float4 rows a bone), absolute like World.
	uint DCLFBoneOffset;
	uint DCLFPreviousBoneOffset;
	uint DCLFBoneRows;
	// The rows in DCLFExtras: LandBlendParams, the three rows of TextureProj, then ProjectedUVParams, 2 and 3.
	uint DCLFExtraOffset;
};

// LightingConstants.h, BindlessShading, by the same index. The frame's (FrameValues, sampled at its start).
struct DCLFShadingRow
{
	float4 MaterialData;
	float4 EmitColor;  // emissive in xyz, the per-object w of SSRParams in w
	// Advanced Skin's SkinPerGeometry (b7): the owning actor's wetness, zero for everything else.
	float4 SkinPerGeometry;
	uint DCLFShadingWritten;  // the CPU's (which components the pass writes)
	uint SkinMaterial;        // Advanced Skin's material table row (Skin.hlsli), 0 for the disabled profile
	uint2 DCLFShadingPadding;
	// TreeParams and WindTimers (xy) for a TreeAnim property, from its tree node: drawn with until TreeWindCS has the entry of its tree's
	// listing (DCLFTreeParamsOf).
	float4 DCLFShadingTreeParams;
	float4 DCLFShadingWindTimers;
	uint4 LandscapeSeamsTextures[2];  // Weight/data views and six borrowed layer views, each descriptor index + 1 in the low 20 bits (LandscapeSeams.hlsli).
};

#	include "Common/DCLFPlacement.hlsli"
#	include "SceneRenderer/FadeRows.hlsli"

#	if defined(DCLF_PULLED)
// A plain indirect draw's push data (DrawLayout.h, kZDrawPush* and kDirectDrawPush*): pushed once per draw call, so nothing in it is a
// draw's own. The first words are the first sequence's buffer view ref, indexed by the draw's instance. The second pair is a device
// address the layout reads: the shadow views' material rows. The CPU-driven pipeline's direct draws (one draw a sequence) also push
// their object word and a flag to use it (DCLFSequenceObjectWord); the GPU path's draws push both 0.
#		if defined(DCLF_FOLIAGE)
// The foliage's compute stages (FoliagePasses.cpp fills it): their sequences are the foliage records, never a direct draw's.
cbuffer DCLFPushData : register(b190)
{
	uint2 DCLFSequencesAddress : packoffset(c0.x);
	uint FoliagePosedIndex : packoffset(c0.z);  // ByteAddressBuffer (RWByteAddressBuffer for the pose): the posed vertices
	uint FoliageBucket : packoffset(c0.w);      // the dispatch's main bucket
	uint FoliageTablesIndex : packoffset(c1.x);
	uint FoliageFrontCCW : packoffset(c1.y);
	uint FoliagePixelsIndex : packoffset(c1.z);
	uint FoliageIdsIndex : packoffset(c1.w);
	uint4 FoliageTargetIndices[2] : packoffset(c2);
	float2 FoliageDepthRange : packoffset(c4.x);
	uint FoliageDepthIndex : packoffset(c5.z);
	uint FoliageViewport : packoffset(c5.w);  // the width, and the height from bit 16
};
static const uint2 DCLFVertexLayout = uint2(0, 0);
static const uint DCLFObjectWordOverride = 0;
static const uint DCLFDirectFlags = 0;
static const uint4 DCLFRowBases = uint4(0, 0, 0, 0);
static const uint2 DCLFDrawRecords = uint2(0, 0);
static const uint DCLFInstanceWord = 0;
#		else
cbuffer DCLFPushData : register(b190)
{
	uint2 DCLFSequencesAddress : packoffset(c0.x);
	uint2 DCLFMaterialRowsAddress : packoffset(c0.z);
	uint2 DCLFVertexLayout : packoffset(c1.x);
	uint DCLFObjectWordOverride : packoffset(c1.z);
	uint DCLFDirectFlags : packoffset(c1.w);   // bit 0: kDirectFlagObjectWord; bit 1: kDirectFlagRelativeRows; bit 2: kDirectFlagDrawRecords
	uint4 DCLFRowBases : packoffset(c2);       // kDirectFlagRelativeRows: the rows' bases' refs (xy: the pipeline rows', zw: the material rows')
	uint2 DCLFDrawRecords : packoffset(c3.x);  // kDirectFlagDrawRecords: the frame's draw buffer's ref
#			if !defined(__spirv__) && !defined(DCLF_START_INSTANCE)
	// D3D12's SV_InstanceID does not count the draw's first instance, so the plain draws' command signature writes the instance into this
	// word (kDrawPushInstance). With Shader Model 6.8 (DCLF_START_INSTANCE) the vertex stage adds SV_StartInstanceLocation instead.
	uint DCLFInstanceWord : packoffset(c5.w);
#			endif
};
#		endif  // DCLF_FOLIAGE

// Set by the stage's main before anything reads it, from the draw's sequence or the vertex stage's output.
static uint DCLFObjectWord;
#		define DCLFObjectIndex (DCLFObjectWord & 0x03FFFFFFu)
#		define DCLFLocalShadowMask ((DCLFObjectWord >> 26) & 0xFu)
#		define DCLFSunMiss ((DCLFObjectWord & 0x80000000u) != 0)
#	else
// The indirect draw's push data (DrawLayout.h, kDrawPushWords): its sequence's bytes 4-75 (Records.h, DrawSequence). The pipeline
// layout resolves the draw's buffers and descriptors from the first four words, the rows' device addresses. Only it reads the words that
// are not declared here.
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

// The object word (Records.h): the object's index in bits 0-25; the local shadow lights BuildDrawsCS selected in bits 26-29 (Light Limit
// Fix's ShadowBitMask, shadow mask channels 0-3); and kObjectSunMiss in the top bit, for a pass with the sun's bits whose bound meets
// none of this frame's cascades.
static const uint DCLFObjectIndex = DCLFObjectWord & 0x03FFFFFFu;
static const uint DCLFLocalShadowMask = (DCLFObjectWord >> 26) & 0xFu;
static const bool DCLFSunMiss = (DCLFObjectWord & 0x80000000u) != 0;
#	endif

// By the draw's object index. A structured buffer, because a per-draw constant buffer address reads no faster on NVIDIA.
StructuredBuffer<DCLFObjectRecord> DCLFObjects : register(t127);
// DrawLayout.h: kPlacementBufferRegister.
StructuredBuffer<DCLFPlacement> DCLFPlacements : register(t123);
// DrawLayout.h: kPaletteBufferRegister. A skinned object's current palette, then the previous frame's.
StructuredBuffer<float4> DCLFPalettes : register(t122);
// DrawLayout.h: kExtrasBufferRegister, at DCLFExtraOffset.
StructuredBuffer<float4> DCLFExtras : register(t126);
// DrawLayout.h: kShadingBufferRegister. The vertex stage reads a tree's wind from it until the tree's entry is made.
StructuredBuffer<DCLFShadingRow> DCLFShading : register(t121);
// The trees' wind (TreeWindCS.hlsl) as made the frame before: three rows an entry, TreeParams, WindTimers and the listing's generation
// (x), the nodeless entry first and tree slot s at entry s + 1. An entry is the object's only for the listing its record names
// (DCLFWindTimers.zw: the tree slot and the generation, never 0). Otherwise the record's own values are drawn.
StructuredBuffer<float4> DCLFTreeWind : register(t124);
// A material's values that change without a write of its row: its texture transform, then its port's frame variables in order (MaterialFrameRow
// in Features/TextureTransforms/TextureTransforms.h). By material slot (DCLFMaterialFrame).
struct DCLFMaterialFrameRow
{
	float4 TexcoordOffset;
	float4 Variables[3];
};
StructuredBuffer<DCLFMaterialFrameRow> DCLFMaterialFrameRows : register(t100);

// Runs a_statement with drawInstance set to a_instance, for the lanes of one draw at a time, so that the draw's rows, statics and object
// are scalar. a_statement is an assignment from the stage's one function.
// The loop takes at most the largest wave's lanes of passes. On the last, every lane still waiting takes its own draw, unkeyed, rather
// than loop until the device is lost (a miscompiled exit). There is one call site: a second inlined copy of the stage makes the pass many
// times slower on NVIDIA D3D12.
#	define DCLF_MAX_WAVE_LANES 64u
#	define DCLF_FOR_EACH_DRAW(a_instance, a_statement)                                                  \
		[loop] for (uint pass = 0; pass < DCLF_MAX_WAVE_LANES; ++pass)                                   \
		{                                                                                                \
			const uint firstInstance = WaveReadLaneFirst(a_instance);                                    \
			[branch] if (min(firstInstance ^ a_instance, DCLF_MAX_WAVE_LANES - 1u - pass) == 0u)         \
			{                                                                                            \
				const uint drawInstance = pass == DCLF_MAX_WAVE_LANES - 1u ? a_instance : firstInstance; \
				a_statement;                                                                             \
				break;                                                                                   \
			}                                                                                            \
		}

#	if defined(DCLF_PULLED) || defined(DCLF_PULLED_VERTICES)
// No DCLF pipeline has input assembly: the pulled builds (DCLF_PULLED) read attributes through their sequence, the CPU pipeline's pushed
// draws (DCLF_PULLED_VERTICES) through their push data.
#		include "Common/DCLFVertexPull.hlsli"
#		if defined(DCLF_PULLED)
static const uint kDCLFSequenceStride = 112;  // Mirrors sizeof(DrawSequence). BuildDrawsCS's DrawSequence

// a_instance is the vertex stage's SV_InstanceID, or the pixel stage's flat copy of it.
// An indirect run's draw (kDirectFlagDrawRecords; Direct/Recorder.h, IndirectDraw) names its record in the frame's draw buffer, which
// holds its sequence's index and its object word. A record's bytes before its draw differ (DrawPipelinesRhi.h, IndirectDrawPrefix),
// so the ref names the first record's draw and the stride is a define.
#			if !defined(DCLF_DRAW_RECORD_STRIDE)
#				define DCLF_DRAW_RECORD_STRIDE 32
#			endif
static uint DCLFDrawRecordWord;
DeviceRef DCLFDrawSequence(uint a_instance)
{
#			if !defined(__spirv__) && !defined(DCLF_START_INSTANCE)
	a_instance += DCLFInstanceWord;  // from its push word (DCLFPushData)
#			endif
#			if defined(VSHADER) && defined(DCLF_VERTEX_WAVE_ONE_DRAW)
	// The wave's lanes are one draw's (ShaderPrograms.cpp), so the compiler reads the draw's rows once a wave, not once a vertex.
	a_instance = WaveReadLaneFirst(a_instance);
#			endif
	if ((DCLFDirectFlags & 4u) != 0) {
		const uint2 record = DeviceLoad(uint2, DeviceRefAdd(DCLFDrawRecords, a_instance * DCLF_DRAW_RECORD_STRIDE + 20), 4);
		DCLFDrawRecordWord = record.y;
		return DeviceRefAdd(DCLFSequencesAddress, record.x * kDCLFSequenceStride);
	}
	return DeviceRefAdd(DCLFSequencesAddress, a_instance * kDCLFSequenceStride);
}
// DrawSequence::objectIndex (byte 20), or a direct draw's pushed one, which has the frame's bits.
uint DCLFSequenceObjectWord(DeviceRef a_sequence)
{
	if ((DCLFDirectFlags & 4u) != 0)
		return DCLFDrawRecordWord;
	return (DCLFDirectFlags & 1u) != 0 ? DCLFObjectWordOverride : DeviceLoad(uint, DeviceRefAdd(a_sequence, 20));
}

// DrawSequence's two vertex buffer views at bytes 24 and 40: ref, size, stride.
DCLFStream DCLFSequenceStream(DeviceRef a_sequence, uint a_stream)
{
	const uint4 view = DeviceLoad(uint4, DeviceRefAdd(a_sequence, 24 + a_stream * 16));
	DCLFStream stream;
	stream.address = view.xy;
	stream.stride = view.w;
	return stream;
}

// The rows as refs (xy the pipeline row's, zw the material row's), from the device addresses in DrawSequence bytes 4-19. With
// kDirectFlagRelativeRows they are offsets from the pushed DCLFRowBases, so the CPU pipeline's sequences outlive the row versions.
uint4 DCLFSequenceRows(DeviceRef a_sequence)
{
	const uint4 rows = DeviceLoad(uint4, DeviceRefAdd(a_sequence, 4));
	// An offset is under 4 GiB: its low word.
	if ((DCLFDirectFlags & 2u) != 0)
		return uint4(DeviceRefAdd(DCLFRowBases.xy, rows.x), DeviceRefAdd(DCLFRowBases.zw, rows.z));
	return uint4(DCLFRefFromBacking(kDCLFBackingPipelineRows, rows.xy), DCLFRefFromBacking(kDCLFBackingMaterialRows, rows.zw));
}
// A shadow sequence's: its key slot's vertex layout, then its material row's ref (relative as in DCLFSequenceRows, else from a device
// address into the shadow rows).
uint4 DCLFSequenceShadowRows(DeviceRef a_sequence)
{
	const uint4 rows = DeviceLoad(uint4, DeviceRefAdd(a_sequence, 4));
	const DeviceRef materialRow = (DCLFDirectFlags & 2u) != 0 ? DeviceRefAdd(DCLFRowBases.zw, rows.z) : DCLFRefFromBacking(kDCLFBackingShadowRows, rows.zw);
	return uint4(rows.xy, materialRow);
}
#		endif

#		if defined(DCLF_PULLED_VERTICES)
// PipelineRowHeader::vertexLayout (at kPipelineRowHeader + 56), as DCLFPipelineVertexLayout reads it in a pulled build.
uint2 DCLFPushedVertexLayout()
{
	return DeviceLoad(uint2, DeviceRefAdd(DCLFRefFromBacking(kDCLFBackingPipelineRows, DCLFPipelineRowAddress), 768 + 56), 8);
}
#		endif
#	endif  // DCLF_PULLED || DCLF_PULLED_VERTICES

#	if defined(DCLF_BOUND_ROWS)
// Lighting's colour pixel stage where each draw's command signature binds its rows as constant buffers (Backend::BoundDrawRows). The two
// rows are types whose value is unused: they pick the accessors' overloads, and differ in shape because HLSL converts between equal ones.
cbuffer DCLFBoundPipelineRow : register(b0, space12)
{
	uint4 DCLFPipelineRowWords[64];  // kPipelineRowBytes
};
cbuffer DCLFBoundMaterialRow : register(b1, space12)
{
	uint4 DCLFMaterialRowWords[64];  // kMaterialRowBytes
};
struct DCLFPipelineRow
{
	uint unused;
};
struct DCLFMaterialRow
{
	uint2 unused;
};
static const DCLFPipelineRow DCLFPipelineRowAddress = { 0 };
static const DCLFMaterialRow DCLFMaterialRowAddress = { 0, 0 };
// A vector of n words is in one register, as HLSL packs a block.
#		define DCLF_BOUND_ROW_ACCESSORS(a_type, a_words)                                                                                             \
			uint DCLFRowUint(a_type a_row, uint a_offset) { return a_words[a_offset >> 4][(a_offset >> 2) & 3]; }                                     \
			uint3 DCLFRowUint3(a_type a_row, uint a_offset) { return (a_offset & 4) != 0 ? a_words[a_offset >> 4].yzw : a_words[a_offset >> 4].xyz; } \
			float DCLFRowFloat(a_type a_row, uint a_offset) { return asfloat(DCLFRowUint(a_row, a_offset)); }                                         \
			float2 DCLFRowFloat2(a_type a_row, uint a_offset)                                                                                         \
			{                                                                                                                                         \
				const uint4 words = a_words[a_offset >> 4];                                                                                           \
				return asfloat((a_offset & 8) != 0 ? words.zw : (a_offset & 4) != 0 ? words.yz :                                                      \
																					  words.xy);                                                      \
			}                                                                                                                                         \
			float3 DCLFRowFloat3(a_type a_row, uint a_offset) { return asfloat(DCLFRowUint3(a_row, a_offset)); }                                      \
			float4 DCLFRowFloat4(a_type a_row, uint a_offset) { return asfloat(a_words[a_offset >> 4]); }
DCLF_BOUND_ROW_ACCESSORS(DCLFPipelineRow, DCLFPipelineRowWords)
DCLF_BOUND_ROW_ACCESSORS(DCLFMaterialRow, DCLFMaterialRowWords)
#	endif

#	if defined(DCLF_PULLED)
// The rows (DrawLayout.h, kMaterialRow*, kPipelineRow*) a pulled Lighting stage reads itself: the material row's PerMaterial block
// (b1), textures and samplers, and the pipeline row's permutation (b4) and all-zero PerTechnique (b0) and PerGeometry (b2) blocks and its
// shadow mask (t14, s14). PulledSource.cpp turns Lighting.hlsl's declarations into these reads.
#		if !defined(DCLF_BOUND_ROWS)
#			define DCLFPipelineRow DeviceRef
static DeviceRef DCLFPipelineRowAddress, DCLFMaterialRowAddress;  // refs
float4 DCLFRowFloat4(DeviceRef a_row, uint a_offset) { return asfloat(DeviceLoad(uint4, DeviceRefAdd(a_row, a_offset), 4)); }
float3 DCLFRowFloat3(DeviceRef a_row, uint a_offset) { return asfloat(DeviceLoad(uint3, DeviceRefAdd(a_row, a_offset), 4)); }
float2 DCLFRowFloat2(DeviceRef a_row, uint a_offset) { return asfloat(DeviceLoad(uint2, DeviceRefAdd(a_row, a_offset), 4)); }
float DCLFRowFloat(DeviceRef a_row, uint a_offset) { return asfloat(DeviceLoad(uint, DeviceRefAdd(a_row, a_offset), 4)); }
uint DCLFRowUint(DeviceRef a_row, uint a_offset) { return DeviceLoad(uint, DeviceRefAdd(a_row, a_offset), 4); }
uint3 DCLFRowUint3(DeviceRef a_row, uint a_offset) { return DeviceLoad(uint3, DeviceRefAdd(a_row, a_offset), 4); }
#		endif
static const uint kDCLFMaterialRowHeader = 768;  // Mirrors kMaterialRowHeader
static const uint kDCLFPipelineRowHeader = 768;  // Mirrors kPipelineRowHeader
static const uint kDCLFPermutationBlock = 512;   // Mirrors kPipelineRowPermutation. One block, both stages
static const uint kDCLFEmptyBlock = 0;           // The technique and geometry blocks, all zero (DrawLayout.h, kPipelineRowPermutation)
// The reflection view's bit in a view's bits (the frame lighting block's c14.x).
static const uint kDCLFViewReflection = 1u << 7;  // Mirrors Reflection::kViewReflection
#		if defined(VSHADER)
static const uint kDCLFMaterialBlock = 0;  // Mirrors kMaterialRowVS
#		else
static const uint kDCLFMaterialBlock = 256;  // Mirrors kMaterialRowPS
#		endif
#		if defined(DCLF_DEPTH_TEX) && defined(PSHADER)
// The diffuse texture's and sampler's heap indices, a flat attribute from the vertex stage, so that the sample does not wait on the row's
// loads.
static uint2 DCLFDepthTexIndices;
#		endif
// A texture's or sampler's heap index is non-uniform, as a wave can hold lanes of several draws, unless the stage shades one draw of the
// wave at a time (DCLF_KEYED_DRAWS).
#		if defined(DCLF_KEYED_DRAWS)
#			define DCLF_ROW_INDEX(a_index) (a_index)
#		else
#			define DCLF_ROW_INDEX(a_index) NonUniformResourceIndex(a_index)
#		endif
// MaterialRowHeader's second word.
uint DCLFMaterialSlot() { return DCLFRowUint(DCLFMaterialRowAddress, kDCLFMaterialRowHeader + 4); }
uint DCLFMaterialTextureIndex(uint a_register)
{
#		if defined(DCLF_DEPTH_TEX) && defined(PSHADER)
	if (a_register == 0)
		return DCLFDepthTexIndices.x;
#		endif
	// MaterialRowHeader: four words (the slot in the second), textures[16], samplers[16], features (TruePBR's t80-t91: Manifest.cpp).
	const uint slot = a_register >= 80 ? 32 + (a_register - 80) : a_register;
	return DCLFRowUint(DCLFMaterialRowAddress, kDCLFMaterialRowHeader + 16 + 4 * slot);
}
uint DCLFMaterialSamplerIndex(uint a_register)
{
#		if defined(DCLF_DEPTH_TEX) && defined(PSHADER)
	if (a_register == 0)
		return DCLFDepthTexIndices.y;
#		endif
	return DCLFRowUint(DCLFMaterialRowAddress, kDCLFMaterialRowHeader + 80 + 4 * a_register);
}
#		if defined(DCLF_FOLIAGE_LIGHT)
// FoliageFeature.cpp's SamplerTable: five rows of an engine sampler's index and, from bit 16, that of its twin with the frame's mip bias;
// then the bias the twins leave out, as a scale of the gradients.
StructuredBuffer<uint4> FoliageSamplers : register(t44);
uint FoliageBiasedSampler(uint a_index)
{
	uint biased = 0;
	[unroll] for (uint row = 0; row < 5; ++row)
	{
		const uint4 twins = FoliageSamplers[row];
		const uint4 found = (twins >> 16) * uint4((twins & 0xFFFFu) == a_index);
		biased |= found.x | found.y | found.z | found.w;
	}
	return biased;
}
float FoliageGradientScale() { return asfloat(FoliageSamplers[5].x); }
#		endif
// PipelineRowHeader: six reserved addresses, the shadow mask's texture and sampler, the vertex layout.
uint DCLFPipelineTextureIndex() { return DCLFRowUint(DCLFPipelineRowAddress, kDCLFPipelineRowHeader + 48); }
uint DCLFPipelineSamplerIndex() { return DCLFRowUint(DCLFPipelineRowAddress, kDCLFPipelineRowHeader + 52); }
#		if !defined(DCLF_BOUND_ROWS)
uint2 DCLFPipelineVertexLayout() { return DeviceLoad(uint2, DeviceRefAdd(DCLFPipelineRowAddress, kDCLFPipelineRowHeader + 56), 8); }
#		endif
// A pulled stage is compiled for its pipeline key's descriptors, so the compiler folds the permutation branches away.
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
float3x4 DCLFRowFloat3x4(DCLFPipelineRow a_row, uint a_offset)
{
	return float3x4(DCLFRowFloat4(a_row, a_offset), DCLFRowFloat4(a_row, a_offset + 16), DCLFRowFloat4(a_row, a_offset + 32));
}
float4x4 DCLFRowFloat4x4(DCLFPipelineRow a_row, uint a_offset)
{
	return float4x4(DCLFRowFloat4(a_row, a_offset), DCLFRowFloat4(a_row, a_offset + 16), DCLFRowFloat4(a_row, a_offset + 32), DCLFRowFloat4(a_row, a_offset + 48));
}
float3x3 DCLFRowFloat3x3(DCLFPipelineRow a_row, uint a_offset)
{
	return float3x3(DCLFRowFloat3(a_row, a_offset), DCLFRowFloat3(a_row, a_offset + 16), DCLFRowFloat3(a_row, a_offset + 32));
}
#		if defined(DCLF_BOUND_ROWS)
float3x4 DCLFRowFloat3x4(DCLFMaterialRow a_row, uint a_offset)
{
	return float3x4(DCLFRowFloat4(a_row, a_offset), DCLFRowFloat4(a_row, a_offset + 16), DCLFRowFloat4(a_row, a_offset + 32));
}
float4x4 DCLFRowFloat4x4(DCLFMaterialRow a_row, uint a_offset)
{
	return float4x4(DCLFRowFloat4(a_row, a_offset), DCLFRowFloat4(a_row, a_offset + 16), DCLFRowFloat4(a_row, a_offset + 32), DCLFRowFloat4(a_row, a_offset + 48));
}
float3x3 DCLFRowFloat3x3(DCLFMaterialRow a_row, uint a_offset)
{
	return float3x3(DCLFRowFloat3(a_row, a_offset), DCLFRowFloat3(a_row, a_offset + 16), DCLFRowFloat3(a_row, a_offset + 32));
}
#		endif
#	else
uint DCLFMaterialSlot() { return DeviceLoad(uint, DeviceRefAdd(DCLFRefFromBacking(kDCLFBackingMaterialRows, DCLFMaterialRowAddress), 768 + 4), 4); }
#	endif  // DCLF_PULLED
// The draw's row of the materials' frame values.
DCLFMaterialFrameRow DCLFMaterialFrame() { return DCLFMaterialFrameRows[DCLFMaterialSlot()]; }
static const uint kDCLFNodelessTree = 0xFFFFFFFEu;  // Mirrors TreeWind::kNodelessTree

// The LOD fade word (LightingDescriptors.h): the fade node's LOD type (bits 0-3) and the fades its pass applies. 0 when nothing fades and
// MaterialData's fades are the property's.
uint DCLFLodFadeFlagsFrom(StructuredBuffer<DCLFObjectRecord> a_objects, StructuredBuffer<DCLFPlacement> a_placements, uint a_object)
{
	const uint fades = a_objects[a_object].DCLFLodFades;
	const float node = a_placements[a_object].LodFadeNode.w;
	const uint word = uint(max(node, 0.0f));
	const uint apply = uint(node >= 0.0f) * uint((word & (kLodFadeHeld | kLodFadeNodeless)) == 0u);
	return fades != 0 && apply != 0 ? fades | (word & 0xFu) : 0u;
}

bool DCLFTreeWindEntry(uint a_object, out uint a_entry)
{
	const float4 joined = DCLFObjects[a_object].DCLFWindTimers;
	const uint slot = asuint(joined.z);
	a_entry = slot == kDCLFNodelessTree ? 0u : slot + 1u;
	return asuint(joined.w) != 0u && asuint(DCLFTreeWind[a_entry * 3u + 2u].x) == asuint(joined.w);
}

// The record's word 6 (TreeLodWind.cpp, kLodRecordWord): the shape's first row in the tree LOD wind buffer, 0 for every other object.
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

// Moves a decal's clip position toward the eye by kDCLFDecalDepthNudge of the depth range, on top of the engine's depth bias. Where that
// bias is none (interiors' modes 7 and 11) the decal sits on its host by an exact depth tie, which the host's Z-prepass and the
// decal's colour draw, two vertex modules, do not keep to the bit. 2^-20 is 16 steps of a D24 depth.
// That is too little up close and far from the origin: a decal and its host each lose up to 1.5 float steps, so a pair can differ by 4
// once rounded, and the nudge is at least that distance along the view. Depth is about 1 - near / w, so a distance d is near * d / w of
// clip z.
static const uint kDCLFRecordDecalNudge = 1u << 8;  // Mirrors kRecordDecalNudge

// The other bits of DCLFRecordFlags, by the kind of draw: a refraction draw has kDCLFRefraction* in bits 2 to 7.
static const uint kDCLFRecordBeastRace = 1u << 0;          // Mirrors kRecordBeastRace. Subsurface Scattering's, per actor
static const uint kDCLFRecordAlphaBlended = 1u << 1;       // Mirrors kRecordAlphaBlended
static const uint kDCLFRecordMeshVariation = 1u << 3;      // Mirrors kRecordMeshVariation. Terrain Variation's
static const uint kDCLFRecordNoGroundBlend = 1u << 4;      // Mirrors kRecordNoGroundBlend. Extended Materials'
static const uint kDCLFRecordSuppressEmittance = 1u << 3;  // Mirrors kRecordEffectSuppressEmittance. An effect draw's
static const uint kDCLFRecordUntestedAlphaRef = 1u << 4;   // Mirrors kRecordEffectUntestedAlphaRef. A blood effect draw's
static const float kDCLFDecalDepthNudge = 1.0 / 1048576.0;
static const float kDCLFDecalFloatSteps = 4.0;
float4 DCLFDecalNudged(float4 a_position, uint a_object, float a_near)
{
	if (!(DCLFObjects[a_object].DCLFRecordFlags & kDCLFRecordDecalNudge))
		return a_position;
	const DCLFPlacement placement = DCLFPlacements[a_object];
	const float largest = max(abs(placement.World[0].w), max(abs(placement.World[1].w), abs(placement.World[2].w)));
	// Its exponent alone, less the 23 mantissa bits.
	const float floatStep = asfloat(asuint(largest) & 0x7F800000u) / 8388608.0;
	precise float offset = max(kDCLFDecalDepthNudge * a_position.w, a_near * kDCLFDecalFloatSteps * floatStep / max(a_position.w, a_near));
	precise float4 position = a_position;
	position.z -= offset;
	return position;
}

float DCLFWorldBoundRadius(uint a_object) { return DCLFPlacements[a_object].Bound.w; }

// MaterialData.z as GetRenderPasses and SetupGeometry make it: the property's alpha times its fade node's currentFade, or for a LOD
// cross-fade's copy (kObjectCrossfadeCopy) the cross-fade factor (+0x14C). The fade root (DCLFRecordFlags bits 9-31, its slot + 1) is
// read in FadeStateCS's state, before its first update in its seed, else in its row, as 0 when no fade update has reached the node
// (FadeUnreached). 1 without a root, or with a row the frame does not hold (generation 0).
float DCLFAlphaFadeFrom(StructuredBuffer<DCLFObjectRecord> a_objects, StructuredBuffer<FadeRootStatic> a_roots, StructuredBuffer<FadeNodeState> a_states,
	StructuredBuffer<FadeRootStatic> a_seeds, uint a_object, bool a_copy)
{
	const uint root = a_objects[a_object].DCLFRecordFlags >> 9;
	if (root == 0)
		return 1;
	const FadeRootStatic row = a_roots[root - 1];
	if (row.Generation == 0)
		return 1;
	FadeNodeState state = a_states[root - 1];
	if (state.Generation != row.Generation) {
		state = FadeUnseededState(row);
		FadeRootStatic seed;
		if (FadeSeedOf(a_seeds, root - 1, row, seed))
			state = seed.Initial;
	}
	return a_copy ? state.Blend : state.CurrentFade;
}

// LightingDescriptors.h, LodFadeFrame: what BSFadeNode::OnVisible's fade value and GetRenderPasses' fade read. The main camera's in every
// view.
struct DCLFLodFadeFrameData
{
	float4 Eye;          // the main camera's world position, its lodAdjust in w
	float4 Thresholds;   // specular start and end, envmap start and end
	float4 Metric;       // metric scale, default scale, the override metric, 1 when overridden
	float4 Divisors[4];  // per LOD type
	float4 State;        // x: 1 when the engine updates the metric at all (else the property's fades stand)
	uint4 ViewBits;      // unread: the view's bits (FrameSlots.h, kViewBitsPixelFrameOffset)
	float4 Decals;       // the decals' start and end (LodFade.h, DecalFadeFrame)
};
// AE 105506's +0x144: the distance to the node's bound centre, scaled by lodAdjust over its LOD type's divisor (the default scale when
// that is not positive), times the metric scale.
float DCLFLodMetric(DCLFLodFadeFrameData a_frame, float3 a_node, uint a_type)
{
	if (a_frame.Metric.w != 0)
		return a_frame.Metric.z;
	const float divisor = a_frame.Divisors[a_type >> 2][a_type & 3];
	const float scale = divisor > 0 ? a_frame.Eye.w / divisor : a_frame.Metric.y;
	return length(a_node - a_frame.Eye.xyz) * scale * a_frame.Metric.x;
}
// AE 105554: 1 up to the start, 0 past the end, where the engine drops the feature.
float DCLFLodFadeAt(float a_metric, float a_start, float a_end)
{
	if (a_end < a_metric)
		return 0;
	if (a_metric <= a_start)
		return 1;
	return saturate((a_metric - a_end) / (a_start - a_end));
}

// What GetRenderPasses multiplies a decal's alpha by (LodFade.h, DecalLodFade): the fade at its fade node's metric, or without a node at
// the distance to its own bound (AE 254670: 1 / 30000 a unit). 1 for what does not fade as a decal.
static const float kDCLFDecalBoundMetric = 1.0 / 30000.0;  // Mirrors kDecalBoundMetric
float DCLFDecalLodFade(DCLFLodFadeFrameData a_frame, float4 a_node, float4 a_bound)
{
	const uint word = uint(max(a_node.w, 0.0f));
	if ((word & kLodFadeDecal) == 0u)
		return 1;
	float metric = 0;
	if ((word & kLodFadeNodeless) != 0u)
		metric = saturate((length(a_bound.xyz - a_frame.Eye.xyz) - a_bound.w) * kDCLFDecalBoundMetric);
	else if (a_frame.State.x != 0)
		metric = DCLFLodMetric(a_frame, a_node.xyz, word & 0xFu);
	else
		return 1;
	return DCLFLodFadeAt(metric, a_frame.Decals.x, a_frame.Decals.y);
}

// An object's pixel-stage values, which PixelRowsCS writes: MaterialData with the LOD fades and the alpha fade applied, EmitColor with
// SSRParams.w, a LOD cross-fade copy's alpha and the alpha test's reference.
struct DCLFPixelObjectRow
{
	float4 MaterialData;
	float4 EmitColorSSR;
	float CopyAlpha;
	float AlphaTestRef;
	float2 Padding;
};
DCLFPixelObjectRow DCLFPixelObjectRowOf(StructuredBuffer<DCLFObjectRecord> a_objects, StructuredBuffer<DCLFShadingRow> a_shading,
	StructuredBuffer<DCLFPlacement> a_placements, StructuredBuffer<FadeRootStatic> a_roots, StructuredBuffer<FadeNodeState> a_states,
	StructuredBuffer<FadeRootStatic> a_seeds, DCLFLodFadeFrameData a_frame, uint a_object)
{
	const DCLFShadingRow shading = a_shading[a_object];
	const uint fades = a_frame.State.x != 0 ? DCLFLodFadeFlagsFrom(a_objects, a_placements, a_object) : 0u;
	const float metric = fades ? DCLFLodMetric(a_frame, a_placements[a_object].LodFadeNode.xyz, fades & 0xF) : 0;
	const float specular = DCLFLodFadeAt(metric, a_frame.Thresholds.x, a_frame.Thresholds.y);
	DCLFPixelObjectRow row;
	row.MaterialData.x = (fades & (1u << 5)) ? DCLFLodFadeAt(metric, a_frame.Thresholds.z, a_frame.Thresholds.w) : shading.MaterialData.x;
	row.MaterialData.y = (fades & (1u << 4)) ? specular : shading.MaterialData.y;
	row.MaterialData.z = shading.MaterialData.z * DCLFAlphaFadeFrom(a_objects, a_roots, a_states, a_seeds, a_object, false) *
	                     DCLFDecalLodFade(a_frame, a_placements[a_object].LodFadeNode, a_placements[a_object].Bound);
	row.MaterialData.w = shading.MaterialData.w;
	row.EmitColorSSR = float4(shading.EmitColor.xyz, (fades & (1u << 4)) ? ((fades & (1u << 6)) ? specular : 0) : shading.EmitColor.w);
	row.CopyAlpha = shading.MaterialData.z * DCLFAlphaFadeFrom(a_objects, a_roots, a_states, a_seeds, a_object, true);
	// The engine's reference is the threshold times the property's alpha, which carries the fade (AE 108317: int(threshold * alpha) / 255), so
	// a fading cut-out keeps its shape.
	row.AlphaTestRef = floor(round(a_objects[a_object].AlphaTestRef * 255.0) * row.MaterialData.z) / 255.0;
	row.Padding = 0;
	return row;
}

#	if defined(PSHADER)
// DrawLayout.h, kFadeStatesRegister and kFadeRootsRegister.
StructuredBuffer<FadeNodeState> DCLFFadeStates : register(t120);
StructuredBuffer<FadeRootStatic> DCLFFadeRoots : register(t119);
// Features/Fades' "fade-seeds" pool, two rows a root slot (FadeSeedRow).
StructuredBuffer<FadeRootStatic> DCLFFadeSeeds : register(t117);
float DCLFAlphaFade(uint a_object, bool a_copy)
{
	return DCLFAlphaFadeFrom(DCLFObjects, DCLFFadeRoots, DCLFFadeStates, DCLFFadeSeeds, a_object, a_copy);
}
// DrawLayout.h, kPixelObjectsRegister. A frame binding of Features/Fades' pool.
StructuredBuffer<DCLFPixelObjectRow> DCLFPixelObjects : register(t116);
#	endif  // PSHADER

#endif  // DCLF_BINDLESS
#endif  // __DCLF_OBJECTS_DEPENDENCY_HLSL__
