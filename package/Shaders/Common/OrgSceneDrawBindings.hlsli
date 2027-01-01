#ifndef __ORG_SCENE_DRAW_BINDINGS_HLSLI__
#define __ORG_SCENE_DRAW_BINDINGS_HLSLI__

// After a scene draw's ORG_RESOURCE list (Common/OrgSceneDraw.hlsli): its Frame and Bones entries as the shared headers read them.

// FrameBuffer as the draw had it bound. Common/NamespacedCBuffer.hlsli loads it raw: DXC emits invalid SPIR-V for a ConstantBuffer view that a
// vertex stage reads.
struct OrgSceneFrameAt
{
	uint FrameSrv;
	uint FrameOffset;
};
static OrgSceneFrameAt OrgSceneFrame = { OrgHandle_Frame, OrgOffset_Frame };
#define ORG_SHARED_FRAMEBUFFER_AT OrgSceneFrame
#define ORG_SHARED_FRAMEBUFFER_RAW

// A shader whose draws are never skinned defines ORG_SCENE_DRAW_NO_BONES.
#if !defined(ORG_SCENE_DRAW_NO_BONES)
static ByteAddressBuffer OrgBonesBuffer = ResourceDescriptorHeap[OrgHandle_Bones];
/** a_palette: 0 the previous frame's, 1 this one's. */
float4 OrgBoneRow(uint a_palette, uint a_row)
{
	return asfloat(OrgBonesBuffer.Load4(OrgOffset_Bones + (a_row * 2 + a_palette) * 16));
}
#endif

#endif  // __ORG_SCENE_DRAW_BINDINGS_HLSLI__
