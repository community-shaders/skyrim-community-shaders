// Block encoder for the terrain RVT bake, one thread per 4x4 block, z = slice. One block per texel of the output, least significant bit first.
// Albedo, normals and RMAOS are BC7, mode 6 only: one RGBA line per block, 7-bit endpoints with a parity bit each and 16 steps between them.
// Endpoints start at the corners of the block's bounding box and are refitted once by least squares.
// Height is BC4 in its 8-value mode, between the block's smallest and largest value.
#include "Common/OrgResources.hlsli"

static const uint kBlocks = 36;  // Mirrors TerrainVT::kTileTexels / 4: a tile's blocks per side

// A run (C++: TerrainVTPasses) encodes a row of tiles at once: a texture per slice, tile t at x = 144 t, and
// z = slice + 4 t. Tile t's blocks go to x = 36 t: the normals, RMAOS and albedo to Blocks' slices, height to HeightBlocks.
// Those textures hold the LOD land. The loaded land is layer t of Land, a slice per channel as RGBA8 (Lighting.hlsl,
// DCLFTerrainBakePS), and covers the LOD land wherever it was drawn: where its albedo's alpha is set.
struct CompressTiles
{
	uint4 Land;  // x: bit t is set when layer t of Land was drawn this frame
};
#define COMPRESS_RESOURCES(X)                   \
	X(SRV, Texture2D<float4>, Scratch0, 0)      \
	X(SRV, Texture2D<float4>, Scratch1, 1)      \
	X(SRV, Texture2D<float4>, Scratch2, 2)      \
	X(SRV, Texture2D<float4>, Scratch3, 3)      \
	X(UAV, RWTexture2DArray<uint4>, Blocks, 0)  \
	X(UAV, RWTexture2D<uint2>, HeightBlocks, 1) \
	X(SRV, Texture2DArray<uint4>, Land, 4)      \
	X(LATCH, CompressTiles, Tiles, 0)
ORG_PUSH_BLOCK(COMPRESS_RESOURCES(ORG_HANDLE))
COMPRESS_RESOURCES(ORG_RESOURCE)

float4 LoadScratch(uint2 texel, uint z)
{
	const uint tile = z >> 2;
	[branch] if ((Tiles.Land.x >> tile) & 1)
	{
		const uint4 land = Land.Load(int4(texel, tile, 0));
		if (land.x >> 24)
			return float4((land[z & 3] >> uint4(0, 8, 16, 24)) & 255) / 255.0;
	}
	const int3 at = int3(texel.x + tile * kBlocks * 4, texel.y, 0);
	switch (z & 3) {
	case 0:
		return Scratch0.Load(at);
	case 1:
		return Scratch1.Load(at);
	case 2:
		return Scratch2.Load(at);
	default:
		return Scratch3.Load(at);
	}
}

static const float kLineSteps = 15.0;  // highest index of a texel

static const uint kAlbedoSlice = 0;
static const uint kNormalSlice = 1;
static const uint kHeightSlice = 3;
static const uint kAlbedoBlockSlice = 2;  // Mirrors kAlbedoBlockSlice in TerrainVTPasses.cpp

struct Endpoint
{
	uint4 bits;  // 7 bits per channel
	uint parity;
	float4 value;
};

/// Quantises an endpoint of a block spanning lo to hi in `slice`.
Endpoint Quantise(float4 target, float4 lo, float4 hi, uint slice)
{
	const uint4 even = uint4(clamp(round(target * 0.5), 0.0, 127.0));
	const uint4 odd = uint4(clamp(round((target - 1.0) * 0.5), 0.0, 127.0));
	const float4 evenError = float4(even * 2) - target;
	const float4 oddError = float4(odd * 2 + 1) - target;
	bool useOdd = dot(oddError, oddError) < dot(evenError, evenError);
	// 0 and 255 need opposite parities. Keep the exact 0 of the TruePBR marker (normal slice blue) and of missing
	// coverage (albedo alpha), then the exact 255 of full coverage.
	if ((slice == kAlbedoSlice && hi.a == 0.0) || (slice == kNormalSlice && hi.b == 0.0))
		useOdd = false;
	else if (lo.a == 255.0)
		useOdd = true;

	Endpoint endpoint;
	endpoint.parity = useOdd ? 1 : 0;
	endpoint.bits = useOdd ? odd : even;
	endpoint.value = float4(endpoint.bits * 2 + endpoint.parity);
	return endpoint;
}

/// Step of `texel` along the line from `start` by `axis`, 0 to kLineSteps.
float Step(float4 texel, float4 start, float4 axis)
{
	return round(saturate(dot(texel - start, axis) / max(dot(axis, axis), 1e-6)) * kLineSteps);
}

/// BC4: a0 = max, a1 = min gives the 8-value mode (a0 > a1); equal endpoints leave every index 0.
uint2 EncodeHeightBlock(float4 texel[16], float lo, float hi)
{
	const uint a0 = uint(hi);
	const uint a1 = uint(lo);
	const float range = hi - lo;
	uint2 bits = 0;  // x: texels 0-7, y: texels 8-15, 24 bits each
	[unroll] for (uint k = 0; k < 16; ++k)
	{
		const float t = range > 0.0 ? saturate((texel[k].a - lo) / range) : 0.0;
		const uint s = uint(round(t * 7.0));
		const uint index = s == 0 ? 1u : (s == 7 ? 0u : 8u - s);
		bits[k >> 3] |= index << ((k & 7) * 3);
	}
	return uint2(a0 | (a1 << 8) | ((bits.x & 0xFFFFu) << 16), (bits.x >> 16) | (bits.y << 8));
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= kBlocks || id.y >= kBlocks)
		return;

	float4 texel[16];
	float4 lo = 255.0;
	float4 hi = 0.0;
	[unroll] for (uint i = 0; i < 16; ++i)
	{
		texel[i] = round(saturate(LoadScratch(uint2(id.x * 4 + (i & 3), id.y * 4 + (i >> 2)), id.z)) * 255.0);
		lo = min(lo, texel[i]);
		hi = max(hi, texel[i]);
	}

	const uint slice = id.z & 3;
	const uint2 at = uint2(id.x + (id.z >> 2) * kBlocks, id.y);
	[branch] if (slice == kHeightSlice)
	{
		HeightBlocks[at] = EncodeHeightBlock(texel, lo.a, hi.a);
		return;
	}

	// The box diagonal the texels follow: a channel that falls as the widest one rises runs the other way.
	const float4 range = hi - lo;
	const float widest = max(max(range.r, range.g), max(range.b, range.a));
	const float4 reference = range.r == widest ? float4(1, 0, 0, 0) : (range.g == widest ? float4(0, 1, 0, 0) : (range.b == widest ? float4(0, 0, 1, 0) : float4(0, 0, 0, 1)));
	const float4 mid = (hi + lo) * 0.5;
	float4 covariance = 0.0;
	[unroll] for (uint n = 0; n < 16; ++n)
	{
		const float4 d = texel[n] - mid;
		covariance += d * dot(d, reference);
	}
	const bool4 falls = covariance < 0.0;
	float4 start = select(falls, hi, lo);
	float4 end = select(falls, lo, hi);

	// Least-squares endpoints for the steps the box gives.
	float startStart = 0.0, startEnd = 0.0, endEnd = 0.0;
	float4 startSum = 0.0, endSum = 0.0;
	[unroll] for (uint j = 0; j < 16; ++j)
	{
		const float t = Step(texel[j], start, end - start) / kLineSteps;
		startStart += (1.0 - t) * (1.0 - t);
		startEnd += (1.0 - t) * t;
		endEnd += t * t;
		startSum += (1.0 - t) * texel[j];
		endSum += t * texel[j];
	}
	const float determinant = startStart * endEnd - startEnd * startEnd;
	if (determinant > 1e-3) {
		start = clamp((startSum * endEnd - endSum * startEnd) / determinant, 0.0, 255.0);
		end = clamp((endSum * startStart - startSum * startEnd) / determinant, 0.0, 255.0);
	}

	// The refit can overshoot the block: a legacy marker below its minimum would read as TruePBR.
	if (slice == kNormalSlice) {
		start.b = clamp(start.b, lo.b, hi.b);
		end.b = clamp(end.b, lo.b, hi.b);
	}

	Endpoint e0 = Quantise(start, lo, hi, slice);
	Endpoint e1 = Quantise(end, lo, hi, slice);
	// The first texel's index drops its top bit, which must be 0.
	if (Step(texel[0], e0.value, e1.value - e0.value) > 7.0) {
		const Endpoint swapped = e0;
		e0 = e1;
		e1 = swapped;
	}

	uint2 indices = 0;  // 4 bits per texel, 0-7 in x and 8-15 in y
	[unroll] for (uint k = 0; k < 16; ++k)
		indices[k >> 3] |= uint(Step(texel[k], e0.value, e1.value - e0.value)) << ((k & 7) * 4);
	// A tie can round to 8 from either end.
	if ((indices.x & 8) != 0)
		indices.x = (indices.x & ~15u) | 7;

	uint4 block;
	block.x = (1u << 6) | (e0.bits.r << 7) | (e1.bits.r << 14) | (e0.bits.g << 21) | (e1.bits.g << 28);
	block.y = (e1.bits.g >> 4) | (e0.bits.b << 3) | (e1.bits.b << 10) | (e0.bits.a << 17) | (e1.bits.a << 24) | (e0.parity << 31);
	block.z = e1.parity | ((indices.x & 7) << 1) | (indices.x & ~15u);
	block.w = indices.y;
	Blocks[uint3(at, slice == kAlbedoSlice ? kAlbedoBlockSlice : slice - 1)] = block;
}
