// Extended Materials terrain RVT feedback: one thread per 8x8 block of the scene depth buffer marks the
// pages (TerrainVT address space) the block's pixel footprint needs.
//
// t0: scene depth. u0: requests (RWByteAddressBuffer), cleared by the caller each frame:
//   byte 0       header uint4 [cameraPageX of mip 0, cameraPageY of mip 0, frame index (0), 0]
//   byte 16      per mip m (512 bytes each): one bit per wrapped page (p & 63), bit = y * 64 + x
//   byte 6160    per mip m: the absolute window origin int2 the bits assume, floor(camera / side_m) - 32.
// Each request also sets the same page at mip + 2 (clamped), so a coarse fallback streams in first, and the coarser
// page TerrainVT::Sample shows until those are baked (t23, the page table), so the LRU never evicts a page on screen.
// Constant buffers: SharedData (b5), FrameBuffer::PerFrame (b12).

#include "Common/FrameBuffer.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli"

Texture2D<float> TexDepth : register(t0);
RWByteAddressBuffer Requests : register(u0);

#define REQUEST_BITMAPS 16
#define REQUEST_ORIGINS (REQUEST_BITMAPS + EM_VT_MIPS * 512)
#define MAX_DISTANCE 200000.0

float3 ReconstructWorld(uint2 pixel, uint2 size, float depth)
{
	const float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(pixel) + 0.5) / float2(size));
	const float4 position = mul(FrameBuffer::CameraViewProjInverse, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
	return position.xyz / position.w;
}

/// Requests the page of `mip` at worldXY, or of the finest coarser mip whose window reaches it.
void Request(float2 worldXY, uint mip)
{
	for (uint m = mip; m < EM_VT_MIPS; m++) {
		const float pageUnits = EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << m);
		const int2 page = (int2)floor(worldXY / pageUnits);
		// The CPU decodes the wrapped bit against this mip's 64-page window (REQUEST_ORIGINS): a page outside it would
		// decode as the page 64 over, on the other side of the camera.
		const int2 origin = (int2)floor(FrameBuffer::CameraPosAdjust.xy / pageUnits) - 32;
		if (all(page >= origin) && all(page < origin + 64)) {
			const uint bit = (uint)(page.y & 63) * 64 + (uint)(page.x & 63);
			Requests.InterlockedOr(REQUEST_BITMAPS + m * 512 + (bit >> 5) * 4, 1u << (bit & 31));
			return;
		}
	}
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const float2 camera = FrameBuffer::CameraPosAdjust.xy;

	if (all(dispatchID == 0)) {
		const int2 cameraPage = (int2)floor(camera / (EM_VT_PAGE_TEXELS * EM_VT_TEXEL0));
		Requests.Store4(0, uint4(cameraPage.x, cameraPage.y, 0, 0));
		for (uint m = 0; m < EM_VT_MIPS; m++) {
			const int2 origin = (int2)floor(camera / (EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << m))) - 32;
			Requests.Store2(REQUEST_ORIGINS + m * 8, uint2(origin));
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
	if (TerrainVT::Lookup(worldXY, w < 1.0 ? mip : min(mip + 1, EM_VT_MIPS - 1), tile, shown) && shown > mip + 2)
		Request(worldXY, shown);
}
