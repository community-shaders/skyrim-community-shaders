#ifndef SCENERENDERER_LIGHTINGVERTEXSTAGES_HLSLI
#define SCENERENDERER_LIGHTINGVERTEXSTAGES_HLSLI

// Decodes the attributes as the engine's input layout for DCLFDrawVertexLayout, which is set first. The Z-prepass and the colour pass share
// it, so both compute the same positions (the colour pass tests EQUAL). The index pool draws without a vertex offset, so a_index is the
// geometry's own vertex index.
// The attributes must match ShaderPrograms.cpp's VertexAttributesOf, or a pipeline is built for a layout that lacks one.
VS_INPUT DCLFPulledInput(uint a_index, DCLFStream a_first, DCLFStream a_second)
{
	DCLFStreamsAt(a_index, a_first, a_second);
	VS_INPUT input;
	input.Position = DCLFPullPosition(a_first, a_second);
	input.TexCoord0 = DCLFPullHalf2(1, a_first, a_second);
#if !defined(MODELSPACENORMALS)
	input.Normal = DCLFPullUnorm4(3, 0, a_first, a_second);
	input.Bitangent = DCLFPullUnorm4(4, 0, a_first, a_second);
#endif
#if defined(VC)
	input.Color = DCLFPullUnorm4(5, 0, a_first, a_second);
#	if defined(LANDSCAPE)
	input.LandBlendWeights1 = DCLFPullUnorm4(7, 0, a_first, a_second);
	input.LandBlendWeights2 = DCLFPullUnorm4(7, 4, a_first, a_second);
#	endif
#endif
#if defined(SKINNED)
	input.BoneWeights = DCLFPullHalf4(6, a_first, a_second);
	input.BoneIndices = DCLFPullUnorm4(6, 8, a_first, a_second);
#endif
#if defined(EYE)
	input.EyeParameter = DCLFPullFloat(8, a_first, a_second);
#endif
	return input;
}

#if defined(DCLF_PULLED)
// Plain indirect draws, one per pipeline, cannot bind a vertex buffer or push data per draw. So this stage reads its draw's sequence, and
// through it the object word, material row and geometry.
// Set before anything reads the rows' blocks (PulledSource.cpp).
void DCLFRowStatics(uint4 a_rows)
{
	DCLFPipelineRowAddress = a_rows.xy;
	DCLFMaterialRowAddress = a_rows.zw;
	DCLFPerMaterialStatics();
	DCLFPermutationStatics();
}

VS_OUTPUT DCLFPulledVertex(uint index, uint a_instance)
{
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	DCLFObjectWord = DCLFSequenceObjectWord(sequence);
	DCLFRowStatics(DCLFSequenceRows(sequence));  // the pipeline row's ref, the material row's
	DCLFDrawVertexLayout = DCLFPipelineVertexLayout();
	const VS_INPUT input = DCLFPulledInput(index, DCLFSequenceStream(sequence, 0), DCLFSequenceStream(sequence, 1));

	DCLFVertexObjectStatics();
#	if defined(TREE_WIND_VS)
	DCLFVertexIndex = index;
#	endif
	VS_OUTPUT vsout = DCLFShade(input);
	// Terrain Blending's depth offset (Utility.hlsl, OFFSET_DEPTH) for a near terrain block's draw into the main depth, pushed per call
	// (kZDrawPushOffsetDepth). 0 for every other Z-prepass call.
	if (DCLFVertexLayout.x != 0)
		vsout.Position.z += 10.0;
	vsout.DCLFDrawInstance = a_instance;
#	if defined(DCLF_DEPTH_TEX)
	vsout.DCLFDepthTex = uint2(DCLFMaterialTextureIndex(0), DCLFMaterialSamplerIndex(0));
#	endif
	return vsout;
}

#	if defined(DCLF_DEPTH_ONLY)
// For a depth pipeline without a pixel stage: the clip position alone, the colour pass's expression to the bit.
struct DCLF_DEPTH_VS_OUTPUT
{
	float4 Position: SV_POSITION0;
};
#		define DCLF_PULLED_VS_OUTPUT DCLF_DEPTH_VS_OUTPUT
#	elif defined(DCLF_DEPTH_ALPHA)
#		define DCLF_PULLED_VS_OUTPUT DCLF_DEPTH_ALPHA_VS_OUTPUT
#	else
#		define DCLF_PULLED_VS_OUTPUT VS_OUTPUT
#	endif

// The lookups go by each lane's own instance, with no loop over the wave's draws: the material descriptors are non-uniform instead
// (PulledTexture).
#	if !defined(DCLF_FOLIAGE)
DCLF_PULLED_VS_OUTPUT main(uint index : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT)
{
	DCLF_ADD_START_INSTANCE(a_instance);
	DCLF_PULLED_VS_OUTPUT vsout;
#		if defined(DCLF_DEPTH_ONLY)
	vsout.Position = DCLFPulledVertex(index, a_instance).Position;
#		elif defined(DCLF_DEPTH_ALPHA)
	const VS_OUTPUT full = DCLFPulledVertex(index, a_instance);
	vsout.Position = full.Position;
	vsout.Surface = float3(full.TexCoord0.xy, full.Color.w);
	vsout.DCLFDraw = uint4(full.DCLFDepthTex, DCLFObjectWord, a_instance);
	if (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::AdditionalAlphaMask)
		vsout.DCLFDraw.y |= kDCLFDepthAlphaMask;
#			if defined(DCLF_FOLIAGE_ID)
	const uint number = DeviceLoad(uint, DCLFDrawSequence(a_instance));  // plus one (BuildDrawsCS)
	vsout.DCLFFoliageId = number != 0 ? FoliageIdWord(number - 1, index) : 0;
#			endif
#		else
	vsout = DCLFPulledVertex(index, a_instance);
#		endif
	return vsout;
}
#	endif  // !DCLF_FOLIAGE

#	if defined(DCLF_FOLIAGE_POSE)
// Octahedral. An axis of no length becomes a value no vertex has.
uint FoliagePackAxis(float3 a_axis)
{
	const float3 n = a_axis / max(abs(a_axis.x) + abs(a_axis.y) + abs(a_axis.z), 1e-12);
	const float2 folded = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	const int2 packed = int2(round(clamp(folded, -1.0, 1.0) * 32767.0));
	return (uint(packed.x) & 0xFFFFu) | (uint(packed.y) << 16);
}

// The vertices of the bucket's draws whose pixels show, 64 a group.
[numthreads(64, 1, 1)] void main(uint3 a_group : SV_GroupID, uint a_lane : SV_GroupIndex) {
	ByteAddressBuffer tables = ResourceDescriptorHeap[FoliageTablesIndex];
	const uint2 groups = tables.Load2(FoliageBucket * kFoliageBucketStride + kFoliageBucketPoseArgs + kFoliageDispatchFirst);
	const uint order = LinearThread(a_group.xy, 1);
	if (order >= groups.y)
		return;
	const uint word = tables.Load(kFoliagePoses + (groups.x + order) * 4);
	const uint number = word & 0xFFFFu, local = word >> 16;
	const uint4 record = DeviceLoad(uint4, DeviceRefAdd(DCLFSequencesAddress, number * kFoliageRecordStride + kFoliageRecordObject), 4);
	const uint vertex = local * kFoliagePoseGroup + a_lane;
	if (vertex >= record.z)
		return;
	const VS_OUTPUT posed = DCLFPulledVertex(vertex, number);
	RWByteAddressBuffer output = ResourceDescriptorHeap[FoliagePosedIndex];
	const uint base = (record.y * kFoliagePoseGroup + vertex) * kFoliagePosedStride;
	output.Store4(base, asuint(float4(posed.WorldPosition.xyz, posed.PreviousWorldPosition.x)));
	output.Store2(base + 16, asuint(posed.PreviousWorldPosition.yz));
#		if defined(SKINNED) || !defined(MODELSPACENORMALS)
	const float3x3 axes = transpose(float3x3(posed.TBN0, posed.TBN1, posed.TBN2));
	output.Store3(base + 24, uint3(FoliagePackAxis(axes[0]), FoliagePackAxis(axes[1]), FoliagePackAxis(axes[2])));
#		endif
	const uint4 colour = uint4(round(saturate(posed.Color) * 255.0));
	output.Store3(base + 36, uint3(asuint(posed.TexCoord0.xy), colour.x | (colour.y << 8) | (colour.z << 16) | (colour.w << 24)));
}
#	endif  // DCLF_FOLIAGE_POSE
#elif defined(DCLF_PULLED_VERTICES)
// The CPU pipeline's pushed draws.
VS_OUTPUT main(uint index : SV_VertexID)
{
	DCLFDrawVertexLayout = DCLFPushedVertexLayout();
	const DCLFStream first = { DCLFVertexBuffer.xy, DCLFVertexStride }, second = { DCLFStreamBuffer.xy, DCLFStreamStride };
#	if defined(TREE_WIND_VS)
	DCLFVertexIndex = index;
#	endif
	DCLFVertexObjectStatics();
	return DCLFShade(DCLFPulledInput(index, first, second));
}
#elif defined(LIGHTING_ORG)
VS_OUTPUT main(uint a_vertexID : SV_VertexID)
{
	DCLFDrawVertexLayout = LightingDraw.VertexLayout;
	const uint index = DCLFPullIndex16(LightingDraw.IndexAddress, LightingDraw.FirstIndex + a_vertexID);
	DCLFStream first = { LightingDraw.VertexAddress, LightingDraw.VertexStride };
	// The draw has one stream. A dynamic shape, such as a face or hair, has no position in it (the layout flags it in the second stream, bit 54):
	// its draw latches them. The position is loaded whatever the layout says, and a null second stream would be a load through a null ref. So the
	// vertex buffer stands for both, and what was loaded is replaced.
	VS_INPUT input = DCLFPulledInput(index, first, first);
	[branch] if (((DCLFDrawVertexLayout.y >> 12) & 1u) == 0)
		input.Position = asfloat(OrgLatch_LightingDraw.Load4(OrgOffset_LightingDraw + LightingDraw.PositionsOffset + index * 16));
	return DCLFShade(input);
}
#endif  // DCLF_PULLED, DCLF_PULLED_VERTICES, LIGHTING_ORG

#endif
