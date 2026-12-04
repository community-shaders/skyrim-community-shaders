#ifndef __ORG_SCENE_DRAW_BINDINGS_HLSLI__
#define __ORG_SCENE_DRAW_BINDINGS_HLSLI__

// After a scene draw's ORG_RESOURCE list (Common/OrgSceneDraw.hlsli): its Frame and Bones entries as the shared headers read them.

// FrameBuffer (the engine's VS_PerFrame, b12) as the draw had it bound, latched with it: the shared
// FrameBuffer's ConstantBuffer view, read in a vertex stage, made DXC emit invalid SPIR-V (a Function-storage
// ConstantBuffer). Common/NamespacedCBuffer.hlsli loads it raw from here instead (ORG_SHARED_FRAMEBUFFER_AT).
struct OrgSceneFrameAt
{
	uint FrameSrv;
	uint FrameOffset;
};
static OrgSceneFrameAt OrgSceneFrame = { OrgHandle_Frame, OrgOffset_Frame };
#define ORG_SHARED_FRAMEBUFFER_AT OrgSceneFrame

// A shader whose draws are never skinned defines ORG_SCENE_DRAW_NO_BONES.
#if !defined(ORG_SCENE_DRAW_NO_BONES)
static ByteAddressBuffer OrgBonesBuffer = ResourceDescriptorHeap[OrgHandle_Bones];
/** @brief Row a_row of palette a_palette (0 previous, 1 current) of the draw's latched bones. */
float4 OrgBoneRow(uint a_palette, uint a_row)
{
	return asfloat(OrgBonesBuffer.Load4(OrgOffset_Bones + (a_palette * 240 + a_row) * 16));
}
#endif

#endif  // __ORG_SCENE_DRAW_BINDINGS_HLSLI__
