// Reduce 4x4 blocks to the farthest depth, or the nearest with NEAREST_DEPTH (0 near, 1 far).
#if defined(NEAREST_DEPTH)
#	define REDUCE min
#	define REDUCE_IDENTITY 1.0
#else
#	define REDUCE max
#	define REDUCE_IDENTITY 0.0
#endif

Texture2D<unorm float> SrcDepth : register(t0);
Texture2D<unorm float> TerrainDepth : register(t1);
SamplerState PointClampSampler : register(s0);

RWTexture2D<float> HiZ : register(u0);

// Must match HiZPyramid::kDownsampleFactor.
#define HIZ_DOWNSAMPLE_FACTOR 4

cbuffer HiZParams : register(b0)
{
	uint2 SrcSize;
	uint2 DstSize;
	float2 InvTexSize;
	uint UseTerrainDepth;
	uint _pad;
};

float4 GatherMinDepth(float2 uv)
{
	float4 depth = SrcDepth.GatherRed(PointClampSampler, uv);
	[branch] if (UseTerrainDepth)
		depth = min(depth, TerrainDepth.GatherRed(PointClampSampler, uv));

	return depth;
}

float LoadMinDepth(int2 pixel)
{
	float depth = SrcDepth.Load(int3(pixel, 0));
	[branch] if (UseTerrainDepth)
		depth = min(depth, TerrainDepth.Load(int3(pixel, 0)));

	return depth;
}

[numthreads(8, 8, 1)] void main(uint3 tid : SV_DispatchThreadID) {
	if (any(tid.xy >= DstSize))
		return;

	const int2 sourceOrigin = int2(tid.xy) * HIZ_DOWNSAMPLE_FACTOR;
	float reduced = REDUCE_IDENTITY;

	[branch] if (all(sourceOrigin + (HIZ_DOWNSAMPLE_FACTOR - 1) < int2(SrcSize)))
	{
		const float2 base = float2(sourceOrigin);
		const float4 q00 = GatherMinDepth((base + float2(1.0, 1.0)) * InvTexSize);
		const float4 q20 = GatherMinDepth((base + float2(3.0, 1.0)) * InvTexSize);
		const float4 q02 = GatherMinDepth((base + float2(1.0, 3.0)) * InvTexSize);
		const float4 q22 = GatherMinDepth((base + float2(3.0, 3.0)) * InvTexSize);
		
		const float4 q = REDUCE(REDUCE(q00, q20), REDUCE(q02, q22));
		reduced = REDUCE(REDUCE(q.x, q.y), REDUCE(q.z, q.w));
	}
	else
	{
		// Far-depth padding keeps partial tiles from occluding visible geometry.
		[unroll] for (int y = 0; y < HIZ_DOWNSAMPLE_FACTOR; ++y)
		{
			[unroll] for (int x = 0; x < HIZ_DOWNSAMPLE_FACTOR; ++x)
			{
				const int2 sourcePixel = sourceOrigin + int2(x, y);
				reduced = REDUCE(reduced, all(sourcePixel < int2(SrcSize)) ? LoadMinDepth(sourcePixel) : 1.0);
			}
		}
	}

	HiZ[tid.xy] = reduced;
}
