// Extended Materials terrain RVT feedback: one thread per 8x8 block of the scene depth buffer marks the
// pages (TerrainVT address space) the block's pixel footprint needs.
//
// TexDepth: scene depth. Requests: 32-bit words, cleared each frame:
//   byte 0       the view, as floats: the camera's position, its forward direction, the length of the view-projection's first row
//                (the zoom), 0
//   byte 32      per mip m (512 bytes each): one bit per wrapped page (p & 63), bit = y * 64 + x
// byte 6176 per mip m: the absolute window origin int2 the bits assume, floor(camera / side_m) - 32. A page outside its mip's
// window is asked for at the finest mip whose window holds it. Each request also sets the page two mips up (clamped), so a
// coarse fallback streams in first, and the coarser page TerrainVT::Sample shows
// until those are baked (TerrainVTPageTable), so the LRU never evicts a page on screen. TerrainVTPasses clears the requests
// with ClearRequests first.

#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"

#define FEEDBACK_RESOURCES(X)                     \
	X(SHARED, ConstantBuffer, Shared, 0)          \
	X(SRV, Texture2D<float>, TexDepth, 0)         \
	X(UAV, RWStructuredBuffer<uint>, Requests, 0) \
	X(EXTERN, Texture2DArray<uint>, TerrainVTPageTable, 23)
// Header resources this shader never reads.
#define FEEDBACK_UNREAD(X)                               \
	X(UNREAD, Texture2DArray<float4>, TerrainVTPool, 32) \
	X(UNREAD, Texture2D<float4>, TerrainVTAlbedo, 57)    \
	X(UNREAD, Texture2D<float>, TerrainVTHeight, 68)     \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)       \
	X(UNREAD, SamplerState, TerrainVTSampler, 7)
ORG_PUSH_BLOCK(FEEDBACK_RESOURCES(ORG_HANDLE))
FEEDBACK_UNREAD(ORG_RESOURCE)

#include "Common/FrameBuffer.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli"

FEEDBACK_RESOURCES(ORG_RESOURCE)

#define REQUEST_BITMAPS 32
#define REQUEST_ORIGINS (REQUEST_BITMAPS + EM_VT_MIPS * 512)
#define MAX_DISTANCE 200000.0

// Word access by the byte offsets of the layout above.
void StoreWord(uint offset, uint value)
{
	Requests[offset >> 2] = value;
}

void OrWord(uint offset, uint value)
{
	InterlockedOr(Requests[offset >> 2], value);
}

float3 ReconstructWorld(uint2 pixel, uint2 size, float depth)
{
	const float2 uv = (float2(pixel) + 0.5) / float2(size);
	const float4 position = mul(FrameBuffer::CameraViewProjInverse, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
	return position.xyz / position.w;
}

// The page of mip `mip` over `worldXY`, and whether it is in the 64-page window around the camera (REQUEST_ORIGINS).
bool PageInWindow(float2 worldXY, uint mip, out int2 page)
{
	const float pageUnits = EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << mip);
	page = (int2)floor(worldXY / pageUnits);
	const int2 origin = (int2)floor(FrameBuffer::CameraPosAdjust.xy / pageUnits) - 32;
	return all(page >= origin) && all(page < origin + 64);
}

// The finest mip from `mip` up whose window holds the page: the finest one that can ever be baked there. A temporal upscaler's
// mip bias at a high display resolution asks for pages past their mip's window from mid distance on.
uint FinestInWindow(float2 worldXY, uint mip)
{
	int2 page;
	while (mip < EM_VT_MIPS - 1 && !PageInWindow(worldXY, mip, page))
		mip++;
	return mip;
}

void Request(float2 worldXY, uint mip)
{
	// The CPU decodes the wrapped bit against the mip's window: a page outside it would decode as the page 64 over, on the
	// other side of the camera.
	int2 page;
	if (!PageInWindow(worldXY, mip, page))
		return;
	const uint bit = (uint)(page.y & 63) * 64 + (uint)(page.x & 63);
	OrWord(REQUEST_BITMAPS + mip * 512 + (bit >> 5) * 4, 1u << (bit & 31));
}

// Zeroes the request words, one per thread, before main.
[numthreads(64, 1, 1)] void ClearRequests(uint3 dispatchID : SV_DispatchThreadID) {
	if (dispatchID.x < REQUEST_ORIGINS / 4 + EM_VT_MIPS * 2)
		StoreWord(dispatchID.x * 4, 0u);
}

	[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID)
{
	const float2 camera = FrameBuffer::CameraPosAdjust.xy;

	if (all(dispatchID == 0)) {
		// Without the jitter, so a still camera gives the same words each frame.
		const float3 across = FrameBuffer::CameraViewProjUnjittered[0].xyz;
		const float3 forward = normalize(FrameBuffer::CameraViewProjUnjittered[3].xyz);
		const float3 eye = FrameBuffer::CameraPosAdjust.xyz;
		StoreWord(0, asuint(eye.x));
		StoreWord(4, asuint(eye.y));
		StoreWord(8, asuint(eye.z));
		StoreWord(12, asuint(forward.x));
		StoreWord(16, asuint(forward.y));
		StoreWord(20, asuint(forward.z));
		StoreWord(24, asuint(length(across)));
		StoreWord(28, 0u);
		for (uint m = 0; m < EM_VT_MIPS; m++) {
			const int2 origin = (int2)floor(camera / (EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << m))) - 32;
			StoreWord(REQUEST_ORIGINS + m * 8, (uint)origin.x);
			StoreWord(REQUEST_ORIGINS + m * 8 + 4, (uint)origin.y);
		}
	}

	uint2 size;
	TexDepth.GetDimensions(size.x, size.y);
	const uint2 pixel = dispatchID.xy * 8 + 4;
	if (any(pixel + 1 >= size))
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
	const float w = TerrainVT::CoarserWeight(level);
	const uint finer = FinestInWindow(worldXY, (uint)level);
	const uint coarser = FinestInWindow(worldXY, min((uint)level + 1, EM_VT_MIPS - 1));
	const uint fallback = min(finer + 2, EM_VT_MIPS - 1);
	if (w < 1.0)
		Request(worldXY, finer);
	if (w > 0.0)
		Request(worldXY, coarser);
	Request(worldXY, fallback);
	uint2 tile;
	uint shown;
	if (TerrainVT::Lookup(worldXY, w < 1.0 ? finer : coarser, tile, shown) && shown > fallback)
		Request(worldXY, shown);
}
