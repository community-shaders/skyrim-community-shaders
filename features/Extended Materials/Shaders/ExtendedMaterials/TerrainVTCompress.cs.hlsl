// BC3 encoder for the terrain RVT bake, one thread per 4x4 block, z = slice. Bounding-box fit (van Waveren,
// "Real-Time DXT Compression"): endpoints are the inset min/max on the block's diagonal; alpha uses the 8-value mode.
// Output: one block per uint4, alpha in xy, colour in zw.

#include "Common/OrgResources.hlsli"

static const uint kBlocks = 36;  // (144 / 4) blocks per side

#if defined(CS_ORG_BINDLESS)
// The graph build (C++: ORGTerrainVT) encodes a row of tiles at once: a texture per slice, tile t at x = 144 t, and
// z = slice + 4 t. Tile t's blocks go to x = 36 t of the block texture's slice.
// Those textures hold the LOD land. The loaded land is layer t of Land, a slice per channel as RGBA8 (Lighting.hlsl,
// DCLFTerrainBakePS), and covers the LOD land wherever it was drawn: where its albedo's alpha is set.
struct CompressTiles
{
	uint4 Land;  // x: bit t is set when layer t of Land was drawn this frame
};
#	define COMPRESS_RESOURCES(X)                  \
		X(SRV, Texture2D<float4>, Scratch0, 0)     \
		X(SRV, Texture2D<float4>, Scratch1, 1)     \
		X(SRV, Texture2D<float4>, Scratch2, 2)     \
		X(SRV, Texture2D<float4>, Scratch3, 3)     \
		X(UAV, RWTexture2DArray<uint4>, Blocks, 0) \
		X(SRV, Texture2DArray<uint4>, Land, 4)     \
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

uint3 BlockOf(uint3 id) { return uint3(id.x + (id.z >> 2) * kBlocks, id.y, id.z & 3); }
#else
Texture2DArray<float4> Scratch : register(t0);
RWTexture2DArray<uint4> Blocks : register(u0);

float4 LoadScratch(uint2 texel, uint z) { return Scratch.Load(int4(texel, z, 0)); }

uint3 BlockOf(uint3 id) { return id; }
#endif

float3 Decode565(uint c)
{
	return float3(float((c >> 11) & 31) / 31.0, float((c >> 5) & 63) / 63.0, float(c & 31) / 31.0) * 255.0;
}

uint Quantise565(float3 c)
{
	uint3 q = uint3(round(c * float3(31.0, 63.0, 31.0) / 255.0));
	return (q.x << 11) | (q.y << 5) | q.z;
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

	// Colour: run the line along the block's diagonal: red and blue flip against green where they fall as it
	// rises (a normal's x against y), else every texel lands far off the line.
	float3 c0rgb = hi.rgb;
	float3 c1rgb = lo.rgb;
	const float3 mid = (hi.rgb + lo.rgb) * 0.5;
	float2 covariance = 0.0;
	[unroll] for (uint n = 0; n < 16; ++n)
	{
		const float3 d = texel[n].rgb - mid;
		covariance += d.xz * d.y;
	}
	if (covariance.x < 0.0) {
		c0rgb.r = lo.r;
		c1rgb.r = hi.r;
	}
	if (covariance.y < 0.0) {
		c0rgb.b = lo.b;
		c1rgb.b = hi.b;
	}

	// Inset the box, quantise, order so colour0 > colour1 (BC3 colour is always 4-colour).
	float3 inset = (c0rgb - c1rgb) / 16.0;
	uint c0 = Quantise565(c0rgb - inset);
	uint c1 = Quantise565(c1rgb + inset);
	if (c0 < c1) {
		uint t = c0;
		c0 = c1;
		c1 = t;
	}
	float3 p0 = Decode565(c0);
	float3 p1 = Decode565(c1);
	float3 axis = p0 - p1;
	float axisLen2 = dot(axis, axis);
	uint colourBits = 0;
	// Position along c1 -> c0 in thirds: 0 -> index 1, 1 -> 3, 2 -> 2, 3 -> 0.
	[unroll] for (uint j = 0; j < 16; ++j)
	{
		float t = axisLen2 > 0.0 ? saturate(dot(texel[j].rgb - p1, axis) / axisLen2) : 0.0;
		uint s = uint(round(t * 3.0));
		colourBits |= ((0x2Du >> (s * 2)) & 3u) << (j * 2);
	}

	// Alpha: a0 = max, a1 = min gives the 8-value mode (a0 > a1); equal endpoints leave every index 0.
	uint a0 = uint(hi.a);
	uint a1 = uint(lo.a);
	float alphaRange = float(a0) - float(a1);
	uint2 alphaBits = 0;  // x: pixels 0-7, y: pixels 8-15, 24 bits each
	[unroll] for (uint k = 0; k < 16; ++k)
	{
		float t = alphaRange > 0.0 ? saturate((texel[k].a - float(a1)) / alphaRange) : 0.0;
		uint s = uint(round(t * 7.0));
		uint idx = s == 0 ? 1u : (s == 7 ? 0u : 8u - s);
		alphaBits[k >> 3] |= idx << ((k & 7) * 3);
	}

	uint2 alphaBlock;
	alphaBlock.x = a0 | (a1 << 8) | ((alphaBits.x & 0xFFFFu) << 16);
	alphaBlock.y = (alphaBits.x >> 16) | (alphaBits.y << 8);
	Blocks[BlockOf(id)] = uint4(alphaBlock, c0 | (c1 << 16), colourBits);
}
