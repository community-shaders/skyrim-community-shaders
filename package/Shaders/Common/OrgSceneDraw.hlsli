#ifndef __ORG_SCENE_DRAW_HLSLI__
#define __ORG_SCENE_DRAW_HLSLI__

// The ORG builds of the scene draws DCLF pulls (Lighting, Utility, Water, Effect) share these. Include it before the shader's
// resource list, which names the draw's FrameBuffer rows (EXTERN_LATCH OrgSceneFrameRows Frame, b12) and its palettes
// (EXTERN_LATCH OrgSceneBones Bones, b9), and Common/OrgSceneDrawBindings.hlsli after ORG_RESOURCE.

// The draw's FrameBuffer rows (b12, c0-c44), as bound.
struct OrgSceneFrameRows
{
	float4 Rows[45];
};

// The draw's palettes (Common/Skinned.hlsli): each row of the previous frame's, then the same row of this frame's. As many as the skin
// has, read by row, so this names only the first.
struct OrgSceneBones
{
	float4 Rows[2];
};

#endif  // __ORG_SCENE_DRAW_HLSLI__
