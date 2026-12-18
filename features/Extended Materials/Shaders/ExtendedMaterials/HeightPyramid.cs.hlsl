// Builds one slice of the Extended Materials height pyramid array
// (layout and use: ExtendedMaterialsHeightPyramid.hlsli).
//
// Each texel stores a conservative (min, max) of one channel of a height texture over a
// pyramid cell grown by one cell on every side. Bilinear samples at any mip are blends of
// top-mip texels near the sample point, so any height the parallax march or shadow reads
// inside a cell lies in its stored range once the caller picks a level whose one-cell
// margin covers the sample footprint (PyramidMinLevel).
//
// PASS 0: exact bounds of every base cell, from the source's top mip, over the texels whose
//         bilinear footprint reaches the cell.            Source -> Scratch level 0
// PASS 1: exact bounds of level Level from level Level-1.  Scratch -> Scratch
// PASS 2: every level's bounds unioned with its 8 neighbours (wrapping), rounded outward
//         to 8 bits, plus the source-size texel.            Scratch -> Output[Slice]

#include "ExtendedMaterials/ExtendedMaterialsHeightPyramidLayout.hlsli"

cbuffer BuildCB : register(b0)
{
	uint Channel;  // source channel holding height
	uint Level;    // PASS 1: level being built
	uint Slice;    // PASS 2: output array slice
	uint BuildPad;
};

Texture2D<float4> Source : register(t0);
RWTexture2D<uint> Scratch : register(u0);  // packed unorm16 min | max << 16, pyramid layout
RWTexture2DArray<float2> Output : register(u1);

uint PackBounds(float lo, float hi)
{
	return (uint)floor(saturate(lo) * 65535.0) | ((uint)ceil(saturate(hi) * 65535.0) << 16);
}

float2 UnpackBounds(uint packed)
{
	return float2(packed & 0xFFFF, packed >> 16) * (1.0 / 65535.0);
}

int WrapIndex(int i, int n)
{
	return ((i % n) + n) % n;
}

#if PASS == 0

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= ExtendedMaterials::PyramidBaseCells))
		return;

	uint2 dims;
	Source.GetDimensions(dims.x, dims.y);
	const float2 texelsPerCell = float2(dims) / ExtendedMaterials::PyramidBaseCells;

	// A bilinear sample inside the cell reads texels floor(x - 0.5) and floor(x - 0.5) + 1,
	// x = uv * dims, so these texels bound every top-mip sample in the cell.
	const int2 first = int2(floor(id.xy * texelsPerCell)) - 1;
	const int2 last = int2(ceil((id.xy + 1) * texelsPerCell));

	float lo = 1.0;
	float hi = 0.0;
	[loop] for (int y = first.y; y <= last.y; y++)
	{
		const int wy = WrapIndex(y, dims.y);
		[loop] for (int x = first.x; x <= last.x; x++)
		{
			const float h = Source.Load(int3(WrapIndex(x, dims.x), wy, 0))[Channel];
			lo = min(lo, h);
			hi = max(hi, h);
		}
	}
	Scratch[id.xy] = PackBounds(lo, hi);
}

#elif PASS == 1

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	const uint n = ExtendedMaterials::PyramidBaseCells >> Level;
	if (any(id.xy >= n))
		return;

	const uint2 childOrigin = ExtendedMaterials::PyramidLevelOrigin(Level - 1);
	const uint2 child = childOrigin + id.xy * 2;
	const float2 b0 = UnpackBounds(Scratch[child]);
	const float2 b1 = UnpackBounds(Scratch[child + uint2(1, 0)]);
	const float2 b2 = UnpackBounds(Scratch[child + uint2(0, 1)]);
	const float2 b3 = UnpackBounds(Scratch[child + uint2(1, 1)]);
	const float lo = min(min(b0.x, b1.x), min(b2.x, b3.x));
	const float hi = max(max(b0.y, b1.y), max(b2.y, b3.y));
	Scratch[ExtendedMaterials::PyramidLevelOrigin(Level) + id.xy] = PackBounds(lo, hi);
}

#elif PASS == 2

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= ExtendedMaterials::PyramidWidth || id.y >= ExtendedMaterials::PyramidHeight)
		return;

	if (all(id.xy == ExtendedMaterials::PyramidInfoTexel)) {
		uint2 dims;
		Source.GetDimensions(dims.x, dims.y);
		// floor(log2): a non-power-of-two size reads as the next smaller one, which only
		// raises PyramidMinLevel.
		Output[uint3(id.xy, Slice)] = float2(firstbithigh(max(dims.x, 1u)), firstbithigh(max(dims.y, 1u))) * (1.0 / 255.0);
		return;
	}

	uint level = 0;
	uint2 cell = id.xy;
	bool inLevel = all(id.xy < ExtendedMaterials::PyramidBaseCells);
	[unroll] for (uint l = 1; l < ExtendedMaterials::PyramidLevels; l++)
	{
		const uint2 origin = ExtendedMaterials::PyramidLevelOrigin(l);
		const uint n = ExtendedMaterials::PyramidBaseCells >> l;
		if (!inLevel && all(id.xy >= origin) && all(id.xy < origin + n)) {
			inLevel = true;
			level = l;
			cell = id.xy - origin;
		}
	}
	if (!inLevel) {
		Output[uint3(id.xy, Slice)] = float2(0.0, 1.0);
		return;
	}

	const int n = (int)(ExtendedMaterials::PyramidBaseCells >> level);
	const int2 origin = (int2)ExtendedMaterials::PyramidLevelOrigin(level);
	float lo = 1.0;
	float hi = 0.0;
	[unroll] for (int dy = -1; dy <= 1; dy++)
	{
		[unroll] for (int dx = -1; dx <= 1; dx++)
		{
			const int2 neighbour = int2(WrapIndex((int)cell.x + dx, n), WrapIndex((int)cell.y + dy, n));
			const float2 b = UnpackBounds(Scratch[origin + neighbour]);
			lo = min(lo, b.x);
			hi = max(hi, b.y);
		}
	}
	// Round outward so the 8-bit store stays conservative.
	Output[uint3(id.xy, Slice)] = float2(floor(lo * 255.0), ceil(hi * 255.0)) * (1.0 / 255.0);
}

#endif
