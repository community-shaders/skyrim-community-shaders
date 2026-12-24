// Drawcall Limit Fix's window entry maps (DCLF::Integrations::InteriorSun, WindowEntries.cpp), the native counterpart of
// WindowShadow.hlsl and Utility.hlsl's INTERIOR_WINDOW_PANE. Each cascade's entry map is drawn with that cascade's own shadow
// view: its VS_PerFrame copy in the view block gives the camera, so an entry lines up with 2x2 texels of the cascade.
// - PaneVS/PanePS: one pane, its vertices pulled from the geometry's buffers, its transform from the frame's placements.
//   With WINDOW_ENTRY_ERASE it writes no entry instead, where a pane covers detected openings (OpeningsOrg.hlsl).
// - InitializeDepthPS: the cascade's depth before its casters, from the finished entry map: the far plane where a window is open,
//   the near plane elsewhere, so only light through an opening reaches a receiver.
#include "Common/OrgResources.hlsli"

struct WindowPane
{
	uint2 ViewFrame;       // the shadow view's VS_PerFrame copy (DeviceRef)
	uint Placements;       // the frame's placement rows' heap index (DCLFPlacement)
	uint ObjectIndex;      // the pane's placement row
	uint2 VertexAddress;   // DeviceRef
	uint2 IndexAddress;    // DeviceRef
	uint2 VertexLayout;    // BSGraphics::VertexDesc
	uint VertexStride;
	uint FirstIndex;
	uint Mask;             // the mask texture's heap index
	uint Sampler;          // its sampler's heap index
	float AlphaReference;
	uint TransmitOnly;
	float4 UVTransform;    // scale in xy, offset in zw
};

struct WindowEntryInit
{
	uint Entries;  // the entry map's heap index
	uint3 Padding;
};

#if defined(WINDOW_ENTRY_INIT)
#	define WINDOW_ENTRIES_ORG_RESOURCES(X) X(PUSH, WindowEntryInit, Init, 0)
#else
#	define WINDOW_ENTRIES_ORG_RESOURCES(X) X(PUSH, WindowPane, Pane, 0)
#endif
ORG_PUSH_BLOCK(WINDOW_ENTRIES_ORG_RESOURCES(ORG_HANDLE))
WINDOW_ENTRIES_ORG_RESOURCES(ORG_RESOURCE)

#define INTERIOR_SUN_WINDOWS
#include "Common/WindowShadow.hlsli"

#if defined(WINDOW_ENTRY_INIT)

float InitializeDepthPS(float4 a_position: SV_Position) : SV_Depth
{
	Texture2D<float> entries = ResourceDescriptorHeap[Init.Entries];
	return WindowShadow::Open(entries.Load(int3(int2(a_position.xy) >> 1, 0))) ? 1.0 : 0.0;
}

#else

#	define DCLF_PULLED_VERTICES
#	include "Common/DCLFVertexPull.hlsli"

// Mirrors DCLFPlacement (SceneRenderer/Gpu/FrameValues): World's rows first, absolute.
struct WindowPanePlacement
{
	float4 World[3];
	float4 Rest[7];
};

// VS_PerFrame (Common/FrameBuffer.hlsli): CameraViewProj at c8, CameraPosAdjust at c40.
static const uint kViewProjBytes = 8 * 16;
static const uint kPosAdjustBytes = 40 * 16;

struct PaneVertex
{
	float4 Position: SV_Position;
	float4 DepthUV: TEXCOORD0;  // clip z and w, then the mask's texcoord
	float ClipDistance: SV_ClipDistance0;
};

float4 LoadRow(DeviceRef a_ref, uint a_row) { return asfloat(DeviceLoad(uint4, DeviceRefAdd(a_ref, a_row * 16))); }

PaneVertex PaneVS(uint a_vertexID: SV_VertexID)
{
	DCLFDrawVertexLayout = Pane.VertexLayout;
	const uint indexNumber = Pane.FirstIndex + a_vertexID;
	const uint indexWord = DeviceLoad(uint, DeviceRefAdd(Pane.IndexAddress, (indexNumber * 2) & ~3u));
	const uint index = (indexNumber & 1) ? (indexWord >> 16) : (indexWord & 0xFFFF);
	DCLFStream first = { Pane.VertexAddress, Pane.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(index, first, second);
	const float4 positionMS = float4(DCLFPullPosition(first, second).xyz, 1);
	const float2 uv = DCLFPullHalf2(1, first, second);

	const DeviceRef frame = Pane.ViewFrame;
	const float4 posAdjust = LoadRow(frame, kPosAdjustBytes / 16);
	const float4x4 viewProj = float4x4(LoadRow(frame, kViewProjBytes / 16), LoadRow(frame, kViewProjBytes / 16 + 1), LoadRow(frame, kViewProjBytes / 16 + 2),
		LoadRow(frame, kViewProjBytes / 16 + 3));
	StructuredBuffer<WindowPanePlacement> placements = ResourceDescriptorHeap[Pane.Placements];
	const WindowPanePlacement placement = placements[Pane.ObjectIndex];
	// Camera-relative, as the view's casters are (Utility.hlsl's DCLF_PULLED World).
	const float3x4 world = float3x4(placement.World[0] - float4(0, 0, 0, posAdjust.x), placement.World[1] - float4(0, 0, 0, posAdjust.y),
		placement.World[2] - float4(0, 0, 0, posAdjust.z));
	const float4 positionWS = float4(mul(world, positionMS), 1);

	PaneVertex output;
	output.Position = mul(viewProj, positionWS);
	output.DepthUV = float4(output.Position.zw, uv * Pane.UVTransform.xy + Pane.UVTransform.zw);
	// A pane sunward of the cascade still lights receivers inside it, so it is flattened onto the near plane, not clipped there.
	output.ClipDistance = output.Position.w - output.Position.z;
	output.Position.z = 0;
	return output;
}

float PanePS(PaneVertex a_input) : SV_Target0
{
#	if defined(WINDOW_ENTRY_ERASE)
	return 0;
#	else
	Texture2D<float4> mask = ResourceDescriptorHeap[Pane.Mask];
	SamplerState maskSampler = SamplerDescriptorHeap[Pane.Sampler];
	const float alpha = mask.Sample(maskSampler, a_input.DepthUV.zw).w;
	// A slanted pane is deeper at one side of the texel than at its centre, and the casters behind it are cut texel by texel.
	const float depth = a_input.DepthUV.x / a_input.DepthUV.y;
	return WindowShadow::EncodePane(depth + 0.5 * fwidth(depth), alpha, Pane.AlphaReference, Pane.TransmitOnly != 0);
#	endif
}

#endif
