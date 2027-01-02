#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#include "LightLimitFix/Common.hlsli"

#define CLUSTER_BUILDING_RESOURCES(X)                      \
	X(SHARED, ConstantBuffer, Shared, 0)                   \
	X(UAV, RWStructuredBuffer<ClusterAABB>, clusters, 0)   \
	X(UAV, RWStructuredBuffer<uint>, lightIndexCounter, 1) \
	X(LATCH, ClusterFrame, Cluster, 0)
ORG_PUSH_BLOCK(CLUSTER_BUILDING_RESOURCES(ORG_HANDLE))

#include "Common/FrameBuffer.hlsli"

CLUSTER_BUILDING_RESOURCES(ORG_RESOURCE)

float3 GetPositionVS(float2 texcoord, float depth)
{
	float4 clipSpaceLocation;
	clipSpaceLocation.xy = texcoord * 2.0f - 1.0f;  // convert from [0,1] to [-1,1]
	clipSpaceLocation.y *= -1;
	clipSpaceLocation.z = depth;
	clipSpaceLocation.w = 1.0f;
	float4 homogenousLocation = mul(FrameBuffer::CameraProjInverse, clipSpaceLocation);
	return homogenousLocation.xyz / homogenousLocation.w;
}

//reference
//https://github.com/Angelo1211/HybridRenderingEngine/

float3 IntersectionZPlane(float3 B, float z_dist)
{
	//Because this is a Z based normal this is fixed
	float3 normal = float3(0.0, 0.0, -1.0);
	float3 d = B;
	//Computing the intersection length for the line and the plane
	float t = z_dist / d.z;  //dot(normal, d);

	//Computing the actual xyz position of the point along the line
	float3 result = t * d;

	return result;
}

[numthreads(64, 1, 1)] void main(uint3 dispatchThreadId : SV_DispatchThreadID) {
	const uint4 ClusterSize = Cluster.ClusterSize;
	const float LightsNear = Cluster.LightsNear;
	const float LightsFar = Cluster.LightsFar;

	uint clusterIndex = dispatchThreadId.x;

	// Resets the counter the culling pass, which runs next, appends with.
	if (clusterIndex == 0)
		lightIndexCounter[0] = 0;

	if (clusterIndex >= ClusterSize.x * ClusterSize.y * ClusterSize.z)
		return;

	uint sliceSize = ClusterSize.x * ClusterSize.y;
	uint3 groupId = uint3(clusterIndex % ClusterSize.x, (clusterIndex % sliceSize) / ClusterSize.x, clusterIndex / sliceSize);

	float2 clusterSize = rcp(float2(ClusterSize.x, ClusterSize.y));

	float2 texcoordMax = (groupId.xy + 1) * clusterSize;
	float2 texcoordMin = groupId.xy * clusterSize;
	float3 maxPointVS = GetPositionVS(texcoordMax, 1.0f);
	float3 minPointVS = GetPositionVS(texcoordMin, 1.0f);

	float clusterNear = LightsNear * pow(abs(LightsFar / LightsNear), groupId.z / float(ClusterSize.z));
	float clusterFar = LightsNear * pow(abs(LightsFar / LightsNear), (groupId.z + 1) / float(ClusterSize.z));

	float3 minPointNear = IntersectionZPlane(minPointVS, clusterNear);
	float3 minPointFar = IntersectionZPlane(minPointVS, clusterFar);
	float3 maxPointNear = IntersectionZPlane(maxPointVS, clusterNear);
	float3 maxPointFar = IntersectionZPlane(maxPointVS, clusterFar);

	float3 minPointAABB = min(min(minPointNear, minPointFar), min(maxPointNear, maxPointFar));
	float3 maxPointAABB = max(max(minPointNear, minPointFar), max(maxPointNear, maxPointFar));

	clusters[clusterIndex].minPoint = float4(minPointAABB, 0.0);
	clusters[clusterIndex].maxPoint = float4(maxPointAABB, 0.0);
}