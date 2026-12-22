// Extended Materials terrain RVT feedback: one thread per 8x8 block of the scene depth buffer marks the
// pages (TerrainVT address space) the block's pixel footprint needs.
//
// t0: scene depth. u0: requests, 32-bit words (a byte-address buffer in D3D11, a uint structured buffer in the
// graph build), cleared each frame:
//   byte 0       header: cameraPageX of mip 0, cameraPageY of mip 0, 0, 0, then counts of blocks: all with a page to ask for,
//                those without any resident page, those that show a coarser page than they ask for, 0
//   byte 32      per mip m (512 bytes each): one bit per wrapped page (p & 63), bit = y * 64 + x
//   byte 6176    per mip m: the absolute window origin int2 the bits assume, floor(camera / side_m) - 32.
// Each request also sets the same page at mip + 2 (clamped), so a coarse fallback streams in first, and the coarser
// page TerrainVT::Sample shows until those are baked (t23, the page table), so the LRU never evicts a page on screen.
// Constant buffer: FrameBuffer::PerFrame (b12).
// Dual-target (Common/OrgResources.hlsli): the graph build (C++: ORGTerrainVT) reads the frame buffer and the page table from
// the heap, and clears the requests with ClearRequests first.

#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"

#if defined(CS_ORG_BINDLESS)
#	define FEEDBACK_RESOURCES(X)                                \
		X(SHARED, ConstantBuffer, Shared, 0)                     \
		X(SRV, Texture2D<float>, TexDepth, 0)                    \
		X(UAV, RWStructuredBuffer<uint>, Requests, 0)            \
		X(EXTERN, Texture2DArray<uint>, TerrainVTPageTable, 23)
#else
#	define FEEDBACK_RESOURCES(X)                                \
		X(SHARED, ConstantBuffer, Shared, 0)                     \
		X(SRV, Texture2D<float>, TexDepth, 0)                    \
		X(UAV, RWByteAddressBuffer, Requests, 0)                 \
		X(EXTERN, Texture2DArray<uint>, TerrainVTPageTable, 23)
#endif
// Header resources this shader never reads.
#define FEEDBACK_UNREAD(X)                                 \
	X(UNREAD, Texture2DArray<float4>, TerrainVTPool, 32)   \
	X(UNREAD, Texture2D<float4>, TerrainVTAlbedo, 57)      \
	X(UNREAD, Texture2D<float>, TerrainVTHeight, 68)       \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)           \
	X(UNREAD, SamplerState, TerrainVTSampler, 7)
ORG_PUSH_BLOCK(FEEDBACK_RESOURCES(ORG_HANDLE))
FEEDBACK_UNREAD(ORG_RESOURCE)

#include "Common/FrameBuffer.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli"

FEEDBACK_RESOURCES(ORG_RESOURCE)

#define REQUEST_BLOCKS 16
#define REQUEST_BITMAPS 32
#define REQUEST_ORIGINS (REQUEST_BITMAPS + EM_VT_MIPS * 512)
#define MAX_DISTANCE 200000.0

// Word access by byte offset, so the layout above reads the same on both targets.
void StoreWord(uint offset, uint value)
{
#if defined(CS_ORG_BINDLESS)
	Requests[offset >> 2] = value;
#else
	Requests.Store(offset, value);
#endif
}

void OrWord(uint offset, uint value)
{
#if defined(CS_ORG_BINDLESS)
	InterlockedOr(Requests[offset >> 2], value);
#else
	Requests.InterlockedOr(offset, value);
#endif
}

void CountBlock(uint offset)
{
#if defined(CS_ORG_BINDLESS)
	InterlockedAdd(Requests[offset >> 2], 1u);
#else
	Requests.InterlockedAdd(offset, 1u);
#endif
}

float3 ReconstructWorld(uint2 pixel, uint2 size, float depth)
{
	const float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(pixel) + 0.5) / float2(size));
	const float4 position = mul(FrameBuffer::CameraViewProjInverse, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
	return position.xyz / position.w;
}

void Request(float2 worldXY, uint mip)
{
	const float pageUnits = EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << mip);
	const int2 page = (int2)floor(worldXY / pageUnits);
	// The CPU decodes the wrapped bit against this mip's 64-page window (REQUEST_ORIGINS): a page outside it would
	// decode as the page 64 over, on the other side of the camera.
	const int2 origin = (int2)floor(FrameBuffer::CameraPosAdjust.xy / pageUnits) - 32;
	if (any(page < origin) || any(page >= origin + 64))
		return;
	const uint bit = (uint)(page.y & 63) * 64 + (uint)(page.x & 63);
	OrWord(REQUEST_BITMAPS + mip * 512 + (bit >> 5) * 4, 1u << (bit & 31));
}

// Zeroes the request words, one per thread, before main.
[numthreads(64, 1, 1)] void ClearRequests(uint3 dispatchID : SV_DispatchThreadID) {
	if (dispatchID.x < REQUEST_ORIGINS / 4 + EM_VT_MIPS * 2)
		StoreWord(dispatchID.x * 4, 0u);
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const float2 camera = FrameBuffer::CameraPosAdjust.xy;

	if (all(dispatchID == 0)) {
		const int2 cameraPage = (int2)floor(camera / (EM_VT_PAGE_TEXELS * EM_VT_TEXEL0));
		StoreWord(0, (uint)cameraPage.x);
		StoreWord(4, (uint)cameraPage.y);
		StoreWord(8, 0u);
		StoreWord(12, 0u);
		for (uint m = 0; m < EM_VT_MIPS; m++) {
			const int2 origin = (int2)floor(camera / (EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << m))) - 32;
			StoreWord(REQUEST_ORIGINS + m * 8, (uint)origin.x);
			StoreWord(REQUEST_ORIGINS + m * 8 + 4, (uint)origin.y);
		}
	}

	uint2 size;
	TexDepth.GetDimensions(size.x, size.y);
	const uint2 activeSize = uint2(clamp(float2(size) * FrameBuffer::DynamicResolutionParams1.xy, 1.0, float2(size)));
	const uint2 pixel = dispatchID.xy * 8 + 4;
	if (any(pixel + 1 >= activeSize))
		return;

	const float depth = TexDepth[pixel];
	if (depth >= 1.0)
		return;
	// Neighbours on sky or at a depth discontinuity would give huge derivatives; use the block centre's depth there.
	float depthX = TexDepth[pixel + uint2(1, 0)];
	float depthY = TexDepth[pixel + uint2(0, 1)];
	depthX = depthX >= 1.0 ? depth : depthX;
	depthY = depthY >= 1.0 ? depth : depthY;

	const float3 position = ReconstructWorld(pixel, size, depth);
	if (dot(position, position) > MAX_DISTANCE * MAX_DISTANCE)
		return;
	const float2 worldXY = position.xy + camera;
	const float2 dx = ReconstructWorld(pixel + uint2(1, 0), size, depthX).xy - position.xy;
	const float2 dy = ReconstructWorld(pixel + uint2(0, 1), size, depthY).xy - position.xy;

	// The page or pair TerrainVT::Sample blends, and a coarse fallback.
	const float level = TerrainVT::MipLevel(dx, dy);
	const uint mip = (uint)level;
	const float w = TerrainVT::CoarserWeight(level);
	if (w < 1.0)
		Request(worldXY, mip);
	if (w > 0.0)
		Request(worldXY, min(mip + 1, EM_VT_MIPS - 1));
	Request(worldXY, min(mip + 2, EM_VT_MIPS - 1));
	uint2 tile;
	uint shown;
	const uint wanted = w < 1.0 ? mip : min(mip + 1, EM_VT_MIPS - 1);
	CountBlock(REQUEST_BLOCKS);
	if (!TerrainVT::Lookup(worldXY, wanted, tile, shown))
		CountBlock(REQUEST_BLOCKS + 4);
	else if (shown > wanted) {
		CountBlock(REQUEST_BLOCKS + 8);
		if (shown > mip + 2)
			Request(worldXY, shown);
	}
}
