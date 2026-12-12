Texture2D<float> MainDepth : register(t0);
Texture2D<float> ShellRasterDepth : register(t1);
Texture2D<float> PreSnowDepth : register(t2);
RWTexture2D<float> BlendedDepth : register(u0);
RWTexture2D<float> BlendedDepth16 : register(u1);

cbuffer DepthSyncCB : register(b2)
{
	uint2 SyncOrigin;
	uint2 SyncExtent;
}

// Screen tiles: the kScreenTile-pixel squares of the shell raster depth that hold a shell pixel. The claim fill
// flags them, ScreenTilesCS lists the flagged ones, and the passes that only touch shell pixels run over the list.
// Mirrors SnowDeformation::kScreenTile.
static const uint kScreenTile = 16;
// Half the tile draws' viewport (SnowDeformation::kScreenTileViewport), a power of two so tile corners land on pixel corners.
static const float kScreenTileHalfViewport = 8192.0;
StructuredBuffer<uint> ScreenTiles : register(t3);

uint2 ScreenTileOrigin(uint a_tile)
{
	return uint2(a_tile & 0xFFFF, a_tile >> 16) * kScreenTile;
}

#if defined(SCREEN_TILE_BUILD)
// One texel a tile, nonzero where the claim fill met a shell pixel.
Texture2D<uint> ScreenTileFlags : register(t1);
RWStructuredBuffer<uint> ScreenTilesOut : register(u2);
// Dispatch arguments at byte 0 and instanced-draw arguments at byte 16; the tile count is uint 0 and uint 5.
RWByteAddressBuffer ScreenTileArgs : register(u3);

[numthreads(8, 8, 1)] void ScreenTilesCS(uint3 dtid : SV_DispatchThreadID) {
	uint2 dims;
	ScreenTileFlags.GetDimensions(dims.x, dims.y);
	if (any(dtid.xy >= dims) || ScreenTileFlags[dtid.xy] == 0)
		return;
	uint slot;
	uint instances;
	ScreenTileArgs.InterlockedAdd(0, 1, slot);
	ScreenTileArgs.InterlockedAdd(20, 1, instances);
	ScreenTilesOut[slot] = dtid.x | (dtid.y << 16);
}
#endif

// The per-pixel bodies take any pixel: a read outside the textures gives 0 and a write there is dropped.
void DepthSyncAt(uint2 p)
{
	float src = MainDepth[p];
	if (ShellRasterDepth[p] <= 0.0 && src >= PreSnowDepth[p])
		return;
	float blended = min(BlendedDepth[p], src);
	BlendedDepth[p] = blended;
	BlendedDepth16[p] = blended;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	uint2 dims;
	MainDepth.GetDimensions(dims.x, dims.y);
	const uint2 p = dtid.xy + SyncOrigin;
	if (any(dtid.xy >= SyncExtent) || any(p >= dims))
		return;
	DepthSyncAt(p);
}

	[numthreads(16, 16, 1)] void DepthSyncTilesCS(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
	DepthSyncAt(ScreenTileOrigin(ScreenTiles[gid.x]) + gtid.xy);
}

RWTexture2D<float> SavedDepth : register(u1);

void SssSyncAt(uint2 p)
{
	const float raster = ShellRasterDepth[p];
	if (raster == 0.0)
		return;
	const float blended = BlendedDepth[p];
	SavedDepth[p] = blended;
	BlendedDepth[p] = min(blended, abs(raster));
}

[numthreads(8, 8, 1)] void SssSyncCS(uint3 dtid : SV_DispatchThreadID) {
	uint2 dims;
	ShellRasterDepth.GetDimensions(dims.x, dims.y);
	const uint2 p = dtid.xy + SyncOrigin;
	if (any(dtid.xy >= SyncExtent) || any(p >= dims))
		return;
	SssSyncAt(p);
}

	[numthreads(16, 16, 1)] void SssSyncTilesCS(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
	SssSyncAt(ScreenTileOrigin(ScreenTiles[gid.x]) + gtid.xy);
}

void SssRestoreAt(uint2 p)
{
	if (ShellRasterDepth[p] != 0.0)
		BlendedDepth[p] = SavedDepth[p];
}

[numthreads(8, 8, 1)] void SssRestoreCS(uint3 dtid : SV_DispatchThreadID) {
	uint2 dims;
	ShellRasterDepth.GetDimensions(dims.x, dims.y);
	const uint2 p = dtid.xy + SyncOrigin;
	if (any(dtid.xy >= SyncExtent) || any(p >= dims))
		return;
	SssRestoreAt(p);
}

	[numthreads(16, 16, 1)] void SssRestoreTilesCS(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
	SssRestoreAt(ScreenTileOrigin(ScreenTiles[gid.x]) + gtid.xy);
}

#if defined(FILL_WINDOW)
#	include "Common/SharedData.hlsli"
#	include "SnowDeformation/SnowShellCB.hlsli"
#endif

Texture2D<float> FillSource : register(t9);

float4 FillVS(uint vertexID : SV_VertexID) : SV_Position
{
	float2 uv = float2((vertexID << 1) & 2, vertexID & 2);
	return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

// One screen tile per instance as two triangles, for a viewport of 2 * kScreenTileHalfViewport pixels at the origin.
float4 FillTilesVS(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID) : SV_Position
{
	static const uint kCorners[6] = { 0, 1, 2, 2, 1, 3 };
	const uint corner = kCorners[vertexID];
	const float2 px = ScreenTileOrigin(ScreenTiles[instanceID]) + uint2(corner & 1, corner >> 1) * kScreenTile;
	return float4(px.x / kScreenTileHalfViewport - 1.0, 1.0 - px.y / kScreenTileHalfViewport, 0.0, 1.0);
}

#if defined(FILL_CLAIM)
#	if defined(FILL_TILE_FLAGS)
// A pixel shader's UAVs sit above its outputs, and the depth output counts as slot 0.
RWTexture2D<uint> ScreenTileFlagsOut : register(u1);
#	endif

float FillPS(float4 pos : SV_Position) : SV_Depth
{
	const float d = FillSource.Load(int3(pos.xy, 0));
#	if defined(FILL_TILE_FLAGS)
	// Flags the screen tile of every shell pixel, the ones discarded below included. Reading the flag first
	// keeps the writes to about one a tile; a lost race only writes the same value again.
	const uint2 tile = uint2(pos.xy) / kScreenTile;
	if (d != 0.0 && ScreenTileFlagsOut[tile] == 0)
		ScreenTileFlagsOut[tile] = 1;
#	endif
	if (d <= 0.0)
		discard;
	return d;
}
#elif defined(FILL_WINDOW)
// Eight steps of a 32-bit depth below 1, over the rounding of the trip to view depth and back.
static const float kFillWindowSlack = 8.0 * 5.9604645e-8;

// The test depth of the early shell prepass, which tests at raster depth: the scene pushed back by the widest
// clamp window a shell pixel behind it can be in. A shell pixel within kShellFarClampMax of the scene is no
// deeper than sceneZ + kShellFarClampMax, which bounds both the far window's start and its width.
float FillPS(float4 pos : SV_Position) : SV_Depth
{
	const float raw = FillSource.Load(int3(pos.xy, 0));
	const float scale = TessScreen.w > 0.5 ? TessScreen.w : 1.0;
	const float sceneZ = SharedData::GetScreenDepth(raw / scale);
	const float farthest = sceneZ + kShellFarClampMax;
	const float reach = farthest > kShellFarClampStart ? min(kShellFarClampBase + farthest * kShellFarClampSlope, kShellFarClampMax) : kShellNearClampWindow;
	// GetScreenDepth inverted at sceneZ + reach.
	const float pushed = scale * (SharedData::CameraData.x - SharedData::CameraData.w / (sceneZ + reach)) / SharedData::CameraData.z;
	return saturate(max(raw, pushed) + kFillWindowSlack);
}
#else
float FillPS(float4 pos : SV_Position) : SV_Depth
{
	return FillSource.Load(int3(pos.xy, 0));
}
#endif

cbuffer TerrainFineCB : register(b1)
{
	float2 FineOriginWorld;
	float2 WindowOriginWorld;
	uint FineDim;
	uint WindowDim;
	float TexelSize;
	float FineTexel;
}
Texture2D<float4> FineSrcWindow : register(t8);
RWTexture2D<float> FineDest : register(u5);

float FineCatmull(float p0, float p1, float p2, float p3, float t)
{
	return 0.5 * (2.0 * p1 + (-p0 + p2) * t + (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * t * t + (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * t * t * t);
}

[numthreads(8, 8, 1)] void TerrainFineCS(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= FineDim))
		return;
	float2 world = FineOriginWorld + float2(id.xy) * FineTexel;
	float2 uf = (world - WindowOriginWorld) / TexelSize;
	int2 i = (int2)floor(uf);
	float2 f = uf - float2(i);
	int2 lo = (i >> 5) << 5;
	int2 hi = lo + 32;
	float h[4][4];
	bool missing = false;
	[unroll] for (int j = 0; j < 4; j++)
	{
		[unroll] for (int k = 0; k < 4; k++)
		{
			int2 sIdx = i + int2(k - 1, j - 1);
			int2 c = clamp(sIdx, lo, hi);
			int2 m = 2 * c - sIdx;
			int2 wm = int2(WindowDim - 1, WindowDim - 1);
			float he = FineSrcWindow.Load(int3(clamp(c, int2(0, 0), wm), 0)).x;
			float hm = FineSrcWindow.Load(int3(clamp(m, int2(0, 0), wm), 0)).x;
			if (he < -50000.0 || hm < -50000.0)
				missing = true;
			h[j][k] = any(sIdx != c) ? 2.0 * he - hm : he;
		}
	}
	float outH = -100000.0;
	[branch] if (!missing)
	{
		float rows[4];
		[unroll] for (int r = 0; r < 4; r++)
			rows[r] = FineCatmull(h[r][0], h[r][1], h[r][2], h[r][3], f.x);
		outH = FineCatmull(rows[0], rows[1], rows[2], rows[3], f.y);
	}
	FineDest[id.xy] = outH;
}
