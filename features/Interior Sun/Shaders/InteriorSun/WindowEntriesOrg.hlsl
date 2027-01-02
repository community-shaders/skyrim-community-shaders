// Drawcall Limit Fix's window entry maps (DCLF::Integrations::InteriorSun, WindowEntries.cpp). Each cascade's entry map is drawn with that cascade's own shadow
// view: its VS_PerFrame copy in the view block gives the camera, so an entry lines up with Step x Step texels of the cascade.
// - PaneVS/PanePS: one pane, its vertices pulled from the geometry's buffers, its transform from the frame's placements.
//   With WINDOW_ENTRY_ERASE it writes no entry instead, where a pane covers detected openings (OpeningsOrg.hlsl).
// - InitializeDepthPS: the cascade's depth before its casters, from the finished entry map: the far plane where a window is open,
//   the near plane elsewhere, so only light through an opening reaches a receiver. A detected opening starts just short of the far plane.
// - CloseClearPS: after the casters, closes the detected openings behind which the cascade has no caster. No receiver of the room is
//   there, and the light would go past its shell.
#include "Common/OrgResources.hlsli"
#include "InteriorSun/PulledShape.hlsli"

struct WindowPane
{
	DeviceRef ViewFrame;  // the shadow view's VS_PerFrame copy
	uint TransmitOnly;
	uint Padding;
	PulledShape Shape;  // its texture is the mask
};

struct WindowEntryInit
{
	uint Entries;  // the entry map's heap index
	uint Step;     // the cascade's texels a side to one entry
	uint2 Padding;
};

struct WindowEntryClose
{
	uint ShadowMaps;  // the cascades' heap index, an array
	uint Slice;       // the cascade's
	uint Step;        // the cascade's texels a side to one entry
	uint Padding;
};

#if defined(WINDOW_ENTRY_INIT)
#	define WINDOW_ENTRIES_ORG_RESOURCES(X) X(PUSH, WindowEntryInit, Init, 0)
#elif defined(WINDOW_ENTRY_CLOSE)
#	define WINDOW_ENTRIES_ORG_RESOURCES(X) X(PUSH, WindowEntryClose, Close, 0)
#else
#	define WINDOW_ENTRIES_ORG_RESOURCES(X) X(PUSH, WindowPane, Pane, 0)
#endif
ORG_PUSH_BLOCK(WINDOW_ENTRIES_ORG_RESOURCES(ORG_HANDLE))
WINDOW_ENTRIES_ORG_RESOURCES(ORG_RESOURCE)

#define INTERIOR_SUN_WINDOWS
#include "Common/WindowShadow.hlsli"

// A cascade's depth before its casters, where only a detected opening lets the sun in: just short of the far plane, which stays the
// panes' own. Both formats of the sun map hold it, 16-bit and 32-bit. A depth from ClearOpeningNear to it counts as no caster.
static const float ClearOpeningDepth = 65534.0 / 65535.0;
static const float ClearOpeningNear = 65533.5 / 65535.0;

#if defined(WINDOW_ENTRY_INIT)

float InitializeDepthPS(float4 a_position : SV_Position) : SV_Depth
{
	Texture2D<float> entries = ResourceDescriptorHeap[Init.Entries];
	const float entry = entries.Load(int3(int2(a_position.xy) / int(Init.Step), 0));
	if (WindowShadow::IsOpening(entry))
		return ClearOpeningDepth;
	return WindowShadow::Open(entry) ? 1.0 : 0.0;
}

#elif defined(WINDOW_ENTRY_CLOSE)

float CloseClearPS(float4 a_position : SV_Position) : SV_Target0
{
	Texture2DArray<float> shadowMaps = ResourceDescriptorHeap[Close.ShadowMaps];
	const int step = int(Close.Step);
	const int2 first = int2(a_position.xy) * step;
	bool clear = true;
	for (int y = 0; y < step; ++y)
		for (int x = 0; x < step; ++x) {
			const float depth = shadowMaps.Load(int4(first + int2(x, y), Close.Slice, 0));
			clear = clear && depth >= ClearOpeningNear && depth < 1.0;
		}
	if (!clear)
		discard;
	return 0;
}

#else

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

PaneVertex PaneVS(uint a_vertexID : SV_VertexID)
{
	const PulledVertex vertex = PullShape(Pane.Shape, a_vertexID);

	const DeviceRef frame = Pane.ViewFrame;
	const float4 posAdjust = LoadRow(frame, kPosAdjustBytes / 16);
	const float4x4 viewProj = float4x4(LoadRow(frame, kViewProjBytes / 16), LoadRow(frame, kViewProjBytes / 16 + 1), LoadRow(frame, kViewProjBytes / 16 + 2),
		LoadRow(frame, kViewProjBytes / 16 + 3));
	// Camera-relative, as the view's casters are (Utility.hlsl's DCLF_PULLED World).
	const float3x4 world = float3x4(vertex.World[0] - float4(0, 0, 0, posAdjust.x), vertex.World[1] - float4(0, 0, 0, posAdjust.y),
		vertex.World[2] - float4(0, 0, 0, posAdjust.z));
	const float4 positionWS = float4(mul(world, vertex.PositionMS), 1);

	PaneVertex output;
	output.Position = mul(viewProj, positionWS);
	output.DepthUV = float4(output.Position.zw, vertex.UV);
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
	const float alpha = SampleAlpha(Pane.Shape, a_input.DepthUV.zw);
	// A slanted pane is deeper at one side of the texel than at its centre, and the casters behind it are cut texel by texel.
	const float depth = a_input.DepthUV.x / a_input.DepthUV.y;
	return WindowShadow::EncodePane(depth + 0.5 * fwidth(depth), alpha, Pane.Shape.AlphaReference, Pane.TransmitOnly != 0);
#	endif
}

#endif
