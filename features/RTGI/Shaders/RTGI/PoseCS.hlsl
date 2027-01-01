#include "RTGI/Bvh.hlsli"

// Poses characters and skinned scenery, such as banners. Every posed mesh has its own copy of the triangles and nodes of its rest pose.
// The first variant skins the triangles like the game's vertex shaders do. REFIT then fits the nodes to them, with one group
// per mesh that goes through the levels of its tree from the deepest up. The shape of the tree stays that of the rest pose

struct Batch
{
	uint from;   // First triangle or node of the rest pose
	uint to;     // First one of the copy
	uint count;  // Up to 64 triangles, or all nodes of a level
	uint mesh;   // Index into PosedMeshes
};

struct PosedMesh
{
	uint firstBone;
	uint firstSkin;
	uint firstNode;  // Of the copy
	uint firstTriangle;
	uint firstLevel;  // After FirstLevel
	uint levels;
};

cbuffer PoseCB : register(b0)
{
	uint FirstLevel;  // Where the batches of nodes start, after those of the triangles
	uint MostLevels;  // Of any mesh
};

StructuredBuffer<Batch> Batches : register(t0);
StructuredBuffer<PosedMesh> PosedMeshes : register(t1);
StructuredBuffer<float4> Bones : register(t5);  // Three rows per bone, relative to the mesh's origin
StructuredBuffer<uint3> Skin : register(t6);    // Per vertex: four half float weights, then four bone indices of 8 bits
RWStructuredBuffer<RTGI::BvhNode> NodesRW : register(u0);
RWStructuredBuffer<RTGI::BvhTriangle> TrianglesRW : register(u1);

#if !defined(REFIT)
float3 Pose(float3 position, PosedMesh mesh, uint vertex)
{
	uint3 skin = Skin[mesh.firstSkin + vertex];
	float4 weights = f16tof32(uint4(skin.x, skin.x >> 16, skin.y, skin.y >> 16));
	uint4 bones = mesh.firstBone + 3 * uint4(RTGI::Bytes(skin.z));
	float3 posed = 0.0;
	[unroll] for (uint i = 0; i < 4; i++)
	{
		float4 rest = float4(position, 1.0);
		posed += weights[i] * float3(dot(Bones[bones[i]], rest), dot(Bones[bones[i] + 1], rest), dot(Bones[bones[i] + 2], rest));
	}
	return posed;
}

void PoseTriangle(Batch batch, PosedMesh mesh, uint index)
{
	RTGI::BvhTriangle t = TrianglesRW[batch.from + index];
	float3 v0 = Pose(t.v0, mesh, t.vertices01 & 0xFFFF);
	float3 v1 = Pose(t.v0 + t.e1, mesh, t.vertices01 >> 16);
	float3 v2 = Pose(t.v0 + t.e2, mesh, t.vertex2);
	t.v0 = v0;
	t.e1 = v1 - v0;
	t.e2 = v2 - v0;
	TrianglesRW[batch.to + index] = t;
}

[numthreads(64, 1, 1)] void main(uint group : SV_GroupID, uint index : SV_GroupIndex) {
	Batch batch = Batches[group];
	if (index < batch.count)
		PoseTriangle(batch, PosedMeshes[batch.mesh], index);
}
#else
void FitNode(Batch batch, PosedMesh mesh, uint index)
{
	static const float STEPS = 254.0;  // Mirrors Builder::Pack, which this repeats for the posed bounds
	RTGI::BvhNode node = NodesRW[batch.from + index];
	uint inner = node.scale >> 24;
	float3 low[8], high[8];
	float3 least = 3e38, most = -3e38;
	uint child;
	[loop] for (child = 0; child < 8; child++)
	{
		low[child] = 3e38;
		high[child] = -3e38;
		if (inner >> child & 1) {
			RTGI::BvhNode below = NodesRW[mesh.firstNode + node.firstNode + countbits(inner & ((1u << child) - 1))];
			float3 size = asfloat(((below.scale >> uint3(0, 8, 16)) & 0xFF) << 23);
			// Empty slots have a high bound of 0
			float3 reach = 0.0;
			[unroll] for (uint axis = 0; axis < 3; axis++)
			{
				float4 a = max(RTGI::Bytes(below.high[0][axis]), RTGI::Bytes(below.high[1][axis]));
				reach[axis] = max(max(a.x, a.y), max(a.z, a.w));
			}
			low[child] = below.origin;
			high[child] = below.origin + size * reach;
		} else {
			uint leaf = RTGI::LeafByte(node.leaves, child);
			uint first = mesh.firstTriangle + node.firstLeaf + (leaf >> 3);
			[loop] for (uint i = 0; i < (leaf & 7); i++)
			{
				RTGI::BvhTriangle t = TrianglesRW[first + i];
				low[child] = min(low[child], t.v0 + min(0.0, min(t.e1, t.e2)));
				high[child] = max(high[child], t.v0 + max(0.0, max(t.e1, t.e2)));
			}
		}
		least = min(least, low[child]);
		most = max(most, high[child]);
	}
	float3 exponent;
	frexp(max(most - least, 1e-3) / STEPS, exponent);
	float3 size = ldexp(1.0, exponent);
	uint3 biased = uint3(exponent + 127);
	node.origin = least;
	node.scale = biased.x | biased.y << 8 | biased.z << 16 | inner << 24;
	uint3 from[8], to[8];
	[unroll] for (child = 0; child < 8; child++)
	{
		from[child] = uint3(clamp(floor((low[child] - least) / size), 0.0, STEPS));
		to[child] = uint3(clamp(ceil((high[child] - least) / size), float3(from[child]) + 1.0, STEPS + 1.0));
		// No ray hits inverted bounds
		bool empty = low[child].x > high[child].x;
		from[child] = empty ? 0xFF : from[child];
		to[child] = empty ? 0 : to[child];
	}
	[unroll] for (uint four = 0; four < 2; four++)
	{
		node.low[four] = from[4 * four] | from[4 * four + 1] << 8 | from[4 * four + 2] << 16 | from[4 * four + 3] << 24;
		node.high[four] = to[4 * four] | to[4 * four + 1] << 8 | to[4 * four + 2] << 16 | to[4 * four + 3] << 24;
	}
	NodesRW[batch.to + index] = node;
}

[numthreads(64, 1, 1)] void main(uint group : SV_GroupID, uint thread : SV_GroupIndex) {
	PosedMesh mesh = PosedMeshes[group];
	[loop] for (uint level = 0; level < MostLevels; level++)
	{
		if (level < mesh.levels) {
			Batch batch = Batches[FirstLevel + mesh.firstLevel + level];
			[loop] for (uint i = thread; i < batch.count; i += 64)
				FitNode(batch, mesh, i);
		}
		// The next level reads these nodes
		DeviceMemoryBarrierWithGroupSync();
	}
}
#endif
