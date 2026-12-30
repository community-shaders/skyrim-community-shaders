// BC7 encoder for the terrain RVT bake, one thread per 4x4 block, z = slice. Mode 6 only: one RGBA line per block,
// 7-bit endpoints with a parity bit each and 16 steps between them. Endpoints start at the corners of the block's
// bounding box and are refitted once by least squares.
// Output: one block per uint4, least significant bit first.

Texture2DArray<float4> Scratch : register(t0);
RWTexture2DArray<uint4> Blocks : register(u0);

static const uint kBlocks = 36;    // (144 / 4) blocks per side
static const float kSteps = 15.0;  // highest index of a texel

static const uint kAlbedoSlice = 0;
static const uint kNormalSlice = 1;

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

/// Step of `texel` along the line from `start` by `axis`, 0 to kSteps.
float Step(float4 texel, float4 start, float4 axis)
{
	return round(saturate(dot(texel - start, axis) / max(dot(axis, axis), 1e-6)) * kSteps);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= kBlocks || id.y >= kBlocks)
		return;

	float4 texel[16];
	float4 lo = 255.0;
	float4 hi = 0.0;
	[unroll] for (uint i = 0; i < 16; ++i)
	{
		texel[i] = round(saturate(Scratch.Load(int4(id.x * 4 + (i & 3), id.y * 4 + (i >> 2), id.z, 0))) * 255.0);
		lo = min(lo, texel[i]);
		hi = max(hi, texel[i]);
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
	float4 start = falls ? hi : lo;
	float4 end = falls ? lo : hi;

	// Least-squares endpoints for the steps the box gives.
	float startStart = 0.0, startEnd = 0.0, endEnd = 0.0;
	float4 startSum = 0.0, endSum = 0.0;
	[unroll] for (uint j = 0; j < 16; ++j)
	{
		const float t = Step(texel[j], start, end - start) / kSteps;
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
	if (id.z == kNormalSlice) {
		start.b = clamp(start.b, lo.b, hi.b);
		end.b = clamp(end.b, lo.b, hi.b);
	}

	Endpoint e0 = Quantise(start, lo, hi, id.z);
	Endpoint e1 = Quantise(end, lo, hi, id.z);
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
	Blocks[id] = block;
}
