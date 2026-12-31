#include "RTGI/ReflectionRays.hlsli"

// The nearest depth of ever larger squares of pixels, by which FollowReflectionsCS skips empty space
RWTexture2D<float> Mip0RW : register(u0);  // Half the size of the screen
RWTexture2D<float> Mip1RW : register(u1);
RWTexture2D<float> Mip2RW : register(u2);
RWTexture2D<float> Mip3RW : register(u3);

static const uint SIDE = 16;
groupshared float GroupDepth[SIDE * SIDE];

float Nearest(uint2 at, uint step)
{
	float2 upper = float2(GroupDepth[at.y * SIDE + at.x], GroupDepth[at.y * SIDE + at.x + step]);
	float2 lower = float2(GroupDepth[(at.y + step) * SIDE + at.x], GroupDepth[(at.y + step) * SIDE + at.x + step]);
	return min(min(upper.x, upper.y), min(lower.x, lower.y));
}

[numthreads(SIDE, SIDE, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint2 at : SV_GroupThreadID) {
	GroupDepth[at.y * SIDE + at.x] = all(pixel < RTGI::Dimensions) ? RTGI::SceneDepthTexture[pixel] : 1.0;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint mip = 0; mip < RTGI::REFLECTION_DEPTH_MIPS; mip++)
	{
		uint step = 1u << mip, whole = step * 2;
		if (all(at % whole == 0)) {
			float nearest = Nearest(at, step);
			GroupDepth[at.y * SIDE + at.x] = nearest;
			uint2 texel = pixel / whole;
			if (mip == 0)
				Mip0RW[texel] = nearest;
			else if (mip == 1)
				Mip1RW[texel] = nearest;
			else if (mip == 2)
				Mip2RW[texel] = nearest;
			else
				Mip3RW[texel] = nearest;
		}
		GroupMemoryBarrierWithGroupSync();
	}
}
