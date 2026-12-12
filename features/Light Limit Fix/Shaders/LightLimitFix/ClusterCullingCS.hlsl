#include "LightLimitFix/Common.hlsli"

// See ClusterBuildingCS.hlsl for the LLF_ORG_BINDLESS build.
#if defined(LLF_ORG_BINDLESS)
#	include "LightLimitFix/OrgBindless.hlsli"
#	define LLF_WORLD_TO_VIEW(p) LLFWorldToView(p)
#	define LLF_DECLARE_RESOURCES \
		LLFLoadLatch(); \
		StructuredBuffer<ClusterAABB> clusters = ResourceDescriptorHeap[ClustersIndex]; \
		StructuredBuffer<Light> lights = ResourceDescriptorHeap[LightsIndex]; \
		RWStructuredBuffer<uint> lightIndexCounter = ResourceDescriptorHeap[LightIndexCounterIndex]; \
		RWStructuredBuffer<uint> lightIndexList = ResourceDescriptorHeap[LightIndexListIndex]; \
		RWStructuredBuffer<LightGrid> lightGrid = ResourceDescriptorHeap[LightGridIndex];
#else
#	include "Common/FrameBuffer.hlsli"
#	define LLF_WORLD_TO_VIEW(p) FrameBuffer::WorldToView(p)
#	define LLF_DECLARE_RESOURCES

cbuffer PerFrame : register(b0)
{
	uint LightCount;
	uint3 pad0;  // Padding for 16-byte alignment: 4 -> 16 bytes
	uint4 ClusterSize;
}

StructuredBuffer<ClusterAABB> clusters : register(t0);
StructuredBuffer<Light> lights : register(t1);

RWStructuredBuffer<uint> lightIndexCounter : register(u0);
RWStructuredBuffer<uint> lightIndexList : register(u1);
RWStructuredBuffer<LightGrid> lightGrid : register(u2);
#endif

//references
//https://github.com/pezcode/Cluster

groupshared float4 sharedLightsVS[GROUP_SIZE];

bool LightIntersectsCluster(float3 position, float radiusSquared, ClusterAABB cluster)
{
	float3 closest = max(cluster.minPoint.xyz, min(position, cluster.maxPoint.xyz));

	float3 dist = closest - position;
	return dot(dist, dist) <= radiusSquared;
}

[numthreads(NUMTHREAD_X, NUMTHREAD_Y, NUMTHREAD_Z)] void main(
	uint3 groupId : SV_GroupID, uint3 dispatchThreadId : SV_DispatchThreadID, uint3 groupThreadId : SV_GroupThreadID, uint groupIndex : SV_GroupIndex) {
	LLF_DECLARE_RESOURCES

	if (groupIndex < LightCount) {
		Light light = lights[groupIndex];
		sharedLightsVS[groupIndex] = float4(LLF_WORLD_TO_VIEW(light.positionWS.xyz), light.radius * light.radius);
	}

	GroupMemoryBarrierWithGroupSync();

	if (any(dispatchThreadId >= uint3(ClusterSize.x, ClusterSize.y, ClusterSize.z)))
		return;

	uint visibleLightCount = 0;

	uint clusterIndex = dispatchThreadId.x +
	                    dispatchThreadId.y * ClusterSize.x +
	                    dispatchThreadId.z * (ClusterSize.x * ClusterSize.y);

	ClusterAABB cluster = clusters[clusterIndex];

	// Counted first, then written straight into lightIndexList, not staged through a local uint[MAX_CLUSTER_LIGHTS]. Such an array is
	// indexed by a runtime value, which no GPU can keep in registers, so it becomes scratch memory (1024 bytes a thread on RDNA2) in
	// the hottest loop of this shader. Testing each light twice costs far less than that traffic, and the second pass gives the same
	// answers: neither the light set nor the cluster changes between the two.
	for (uint i = 0; i < LightCount; i++) {
		float4 lightVS = sharedLightsVS[i];

		[branch] if (LightIntersectsCluster(lightVS.xyz, lightVS.w, cluster))
		{
			visibleLightCount++;
			if (visibleLightCount >= MAX_CLUSTER_LIGHTS)
				break;
		}
	}

	uint offset = 0;
	InterlockedAdd(lightIndexCounter[0], visibleLightCount, offset);

	// The list holds an average budget per cluster; clamp to what remains.
	uint capacity, stride;
	lightIndexList.GetDimensions(capacity, stride);
	visibleLightCount = min(visibleLightCount, capacity - min(offset, capacity));

	uint written = 0;

	for (uint k = 0; k < LightCount && written < visibleLightCount; k++) {
		float4 lightVS = sharedLightsVS[k];

		[branch] if (LightIntersectsCluster(lightVS.xyz, lightVS.w, cluster))
		{
			lightIndexList[offset + written] = k;
			written++;
		}
	}

	LightGrid output = {
		offset, visibleLightCount, 0, 0
	};

	lightGrid[clusterIndex] = output;
}

//https://www.3dgep.com/forward-plus/#Grid_Frustums_Compute_Shader
/*
function CullLights( L, C, G, I )
    Input: A set L of n lights.
    Input: A counter C of the current index into the global light index list.
    Input: A 2D grid G of index offset and count in the global light index list.
    Input: A list I of global light index list.
    Output: A 2D grid G with the current tiles offset and light count.
    Output: A list I with the current tiles overlapping light indices appended to it.

1.  let t be the index of the current tile  ; t is the 2D index of the tile.
2.  let i be a local light index list       ; i is a local light index list.
3.  let f <- Frustum(t)                     ; f is the frustum for the current tile.

4.  for l in L                      ; Iterate the lights in the light list.
5.      if Cull( l, f )             ; Cull the light against the tile frustum.
6.          AppendLight( l, i )     ; Append the light to the local light index list.

7.  c <- AtomicInc( C, i.count )    ; Atomically increment the current index of the
                                    ; global light index list by the number of lights
                                    ; overlapping the current tile and store the
                                    ; original index in c.

8.  G(t) <- ( c, i.count )          ; Store the offset and light count in the light grid.

9.  I(c) <- i                       ; Store the local light index list into the global
                                    ; light index list.
*/