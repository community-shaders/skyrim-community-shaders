#include "RTGI/MirrorRays.hlsli"

// The nearest depth of ever larger squares of pixels, by which FollowMirrorsCS skips empty space
RWTexture2D<float> Mip0RW : register(u0);
RWTexture2D<float> Mip1RW : register(u1);
RWTexture2D<float> Mip2RW : register(u2);
RWTexture2D<float> Mip3RW : register(u3);
RWTexture2D<float> Mip4RW : register(u4);

static const uint SIDE = 16;
groupshared float GroupDepth[SIDE * SIDE];

float Nearest(uint2 at, uint step)
{
	float2 upper = float2(GroupDepth[at.y * SIDE + at.x], GroupDepth[at.y * SIDE + at.x + step]);
	float2 lower = float2(GroupDepth[(at.y + step) * SIDE + at.x], GroupDepth[(at.y + step) * SIDE + at.x + step]);
	return min(min(upper.x, upper.y), min(lower.x, lower.y));
}

[numthreads(SIDE, SIDE, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint2 at : SV_GroupThreadID) {
	float depth = all(pixel < RTGI::Dimensions) ? RTGI::SceneDepthTexture[pixel] : 1.0;
	Mip0RW[pixel] = depth;
	GroupDepth[at.y * SIDE + at.x] = depth;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint mip = 1; mip < RTGI::MIRROR_DEPTH_MIPS; mip++)
	{
		uint step = 1u << (mip - 1), whole = step * 2;
		if (all(at % whole == 0)) {
			float nearest = Nearest(at, step);
			GroupDepth[at.y * SIDE + at.x] = nearest;
			uint2 texel = pixel / whole;
			if (mip == 1)
				Mip1RW[texel] = nearest;
			else if (mip == 2)
				Mip2RW[texel] = nearest;
			else if (mip == 3)
				Mip3RW[texel] = nearest;
			else
				Mip4RW[texel] = nearest;
		}
		GroupMemoryBarrierWithGroupSync();
	}
}
