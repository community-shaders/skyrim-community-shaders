// Simplex noise into a 3D texture, dispatched by Features/VolumetricLighting/VolumetricLightingPasses.
#include "Common/OrgResources.hlsli"
#include "Common/VolumetricLightingConstants.hlsli"

#define PERLIN_NOISE_RESOURCES(X) X(UAV, RWTexture3D<float4>, Output0, 0) X(LATCH, PerlinNoiseConstants, PerTechnique, 0)
ORG_PUSH_BLOCK(PERLIN_NOISE_RESOURCES(ORG_HANDLE))
PERLIN_NOISE_RESOURCES(ORG_RESOURCE)

/** @brief A pseudorandom order of 0 to 288. */
float4 Permute(float4 a_value)
{
	const float4 value = a_value * (a_value * 34.0 + 1.0);
	return value - floor(value * 0.0034602077) * 289.0;
}

[numthreads(32, 32, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const float3 position = ((float3)dispatchID + float3(0.2, 0.0, 0.0)) / PerTechnique.Size.xyz * 80.0;

	// The simplex around the position, and the position from each of its four corners.
	const float3 cell = floor(position + dot(position, 0.33333334));
	const float3 from0 = position - cell + dot(cell, 0.16666667);
	const float3 isAbove = (float3)(from0.xyz >= from0.yzx);
	const float3 isBelow = 1.0 - isAbove.zxy;
	const float3 corner1 = min(isBelow, isAbove);
	const float3 corner2 = max(isBelow, isAbove);
	const float3 from1 = from0 - corner1 + 0.16666667;
	const float3 from2 = from0 - corner2 + 0.33333334;
	const float3 from3 = from0 - 0.5;

	const float3 wrapped = cell - floor(cell * 0.0034602077) * 289.0;
	float4 hash = Permute(float4(0.0, corner1.z, corner2.z, 1.0) + wrapped.z);
	hash = Permute(wrapped.y + hash + float4(0.0, corner1.y, corner2.y, 1.0));
	hash = Permute(wrapped.x + hash + float4(0.0, corner1.x, corner2.x, 1.0));

	// A gradient a corner, from a 7x7 grid of points folded onto an octahedron.
	const float4 index = hash - floor(hash * 0.020408165) * 49.0;
	const float4 row = floor(index * 0.14285715);
	const float4 x = row * 0.2857143 - 0.9285714;
	const float4 y = (index - row * 7.0) * 0.2857143 - 0.9285714;
	const float4 z = 1.0 - abs(x) - abs(y);
	const float4 fold = -(float4)(0.0 >= z);
	const float4 foldedX = (floor(x) * 2.0 + 1.0) * fold + x;
	const float4 foldedY = (floor(y) * 2.0 + 1.0) * fold + y;
	const float3 gradient0 = float3(foldedX.x, foldedY.x, z.x);
	const float3 gradient1 = float3(foldedX.y, foldedY.y, z.y);
	const float3 gradient2 = float3(foldedX.z, foldedY.z, z.z);
	const float3 gradient3 = float3(foldedX.w, foldedY.w, z.w);
	const float4 lengths = float4(dot(gradient0, gradient0), dot(gradient1, gradient1), dot(gradient2, gradient2), dot(gradient3, gradient3));
	const float4 scale = 1.7928429 - lengths * 0.85373473;  // about 1 / sqrt(lengths)

	float4 weight = max(0.6 - float4(dot(from0, from0), dot(from1, from1), dot(from2, from2), dot(from3, from3)), 0.0);
	weight *= weight;
	weight *= weight;
	const float4 slope = float4(dot(gradient0 * scale.x, from0), dot(gradient1 * scale.y, from1), dot(gradient2 * scale.z, from2), dot(gradient3 * scale.w, from3));
	Output0[dispatchID] = dot(weight, slope) * 21.0 + 0.5;
}
