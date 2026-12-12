// View Modes screen pass: colours each surface by how many lights reach it.
// The lights LLF assigned to the pixel's cluster are counted when their radius reaches the
// pixel's world position, so the colours follow the geometry rather than the cluster grid.

#include "LightLimitFix/Common.hlsli"
#include "ViewModes/ScreenPass.hlsli"

StructuredBuffer<LightGrid> LightGridBuffer : register(t1);
StructuredBuffer<Light> Lights : register(t2);
StructuredBuffer<uint> LightIndexList : register(t3);

// Mirrors LightLimitFix::LightCountViewCB.
cbuffer LightCountParams : register(b1)
{
	uint4 ClusterSize;
	float LightsNear;
	float LightsFar;
	float ScaleMax;
	float pad0;
};

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	ViewModes::Pixel pixel;
	if (!ViewModes::GetPixel(dispatchID.xy, pixel))
		return;

	// Same slice mapping as LightLimitFix::GetClusterIndex, with the planes the grid was built with.
	const float viewDepth = max(pixel.viewDepth, LightsNear);
	const uint clusterZ = (uint)(log(viewDepth / LightsNear) * ClusterSize.z / log(LightsFar / LightsNear));
	const uint3 cluster = uint3(uint2(pixel.uv * ClusterSize.xy), clusterZ);
	if (any(cluster >= ClusterSize.xyz)) {
		ViewModes::Write(pixel.coord, ViewModes::NoDataColor);
		return;
	}

	const LightGrid grid = LightGridBuffer[cluster.x + ClusterSize.x * cluster.y + ClusterSize.x * ClusterSize.y * cluster.z];

	// A light reaches this point when the point is inside its radius and the light is not faded out.
	uint count = 0;
	for (uint i = 0; i < grid.lightCount; i++) {
		const Light light = Lights[LightIndexList[grid.offset + i]];
		const float3 toLight = light.positionWS.xyz - pixel.positionWS;
		if (light.fade > 0.0 && dot(toLight, toLight) < light.radius * light.radius)
			count++;
	}

	float3 color;
	if (grid.lightCount >= MAX_CLUSTER_LIGHTS)
		color = float3(1.0, 0.0, 1.0);  // The cluster hit LLF's per-cluster cap; lights past it are skipped.
	else if (count == 0)
		color = ViewModes::NoDataColor;
	else
		color = ViewModes::Turbo(count / ScaleMax);

	ViewModes::Write(pixel.coord, color);
}
