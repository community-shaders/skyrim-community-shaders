// Drawcall Limit Fix. The ray scene's tree LOD: an instance for each tree of the game's tree LOD, after the object slots' and the grass's
// (RayTreeLod.cpp). It reads the tables the tree LOD draws read, through the refs of their draw row.
//
// The trees stand as DistantTree.hlsl places them, without Tree Wind.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

#include "Common/DeviceRef.hlsli"
#include "Common/LinearDispatch.hlsli"
#include "Common/RayScene.hlsli"

// Must match TreeLodSet::Constants in RayTreeLod.cpp.
cbuffer TreeLodConstants : register(b0)
{
	uint2 Draw;           // ref: TreeInstances::DrawRow
	uint MeshesIndex;     // StructuredBuffer<TreeMesh>, by tree LOD mesh slot
	uint InstancesIndex;  // RWStructuredBuffer<Instance>
	uint ObjectsIndex;    // RWStructuredBuffer<RaySceneObject>
	uint FrameIndex;      // RWStructuredBuffer<uint>: FrameRow in RayStructures.h
	uint Mode;            // kClear or kPlace
	uint Most;            // instances
	uint FirstInstance;
	uint FirstRow;
	uint Rows;  // a mesh each
	uint Padding;
	float3 Anchor;
	uint Padding2;
}

static const uint kClear = 0;

// Must match MeshSetRow in RayMeshSet.h.
struct TreeMesh
{
	uint2 Structure;
	uint Layout;
	uint Padding;
};

// The APIs' instance layout.
struct Instance
{
	float4 Transform[3];
	uint IdAndMask;
	uint ContributionAndFlags;
	uint2 Structure;
};
static const uint kInstanceCullDisable = 1u << 0;
static const uint kInstanceForceNonOpaque = 1u << 3;

// FrameRow.
static const uint kActiveInstancesWord = 5, kMissingInstancesWord = 6, kWaitingInstancesWord = 7, kTreeLodWord = 13;

// TreeInstancesLayout.h: DrawRow, then the rows it names.
static const uint kInstances = 0, kShapes = 8, kMeshes = 16, kTexture = 32, kSampler = 36, kAlphaRef = 40, kShapeSlots = 44;
static const uint kShapeBytes = 32, kInstanceBytes = 32, kMeshBytes = 32, kMaxGroupInstances = 75;

DeviceRef Table(uint a_offset) { return DeviceLoad(uint2, DeviceRefAdd(Draw, a_offset), 8); }
uint Word(DeviceRef a_row, uint a_offset) { return DeviceLoad(uint, DeviceRefAdd(a_row, a_offset), 4); }

void WriteRow(uint a_mesh)
{
	RaySceneObject object = (RaySceneObject)0;
	StructuredBuffer<TreeMesh> meshes = ResourceDescriptorHeap[MeshesIndex];
	const TreeMesh held = meshes[a_mesh];
	// Without a structure no instance names the row.
	if (any(held.Structure) && Word(Draw, kShapeSlots) != 0) {
		const DeviceRef mesh = DeviceRefAdd(Table(kMeshes), a_mesh * kMeshBytes);
		object.Vertices = DeviceLoad(uint2, mesh, 8);
		object.Indices = DeviceLoad(uint2, DeviceRefAdd(mesh, 8), 8);
		object.Layout = held.Layout;
		object.Flags = kRaySceneObjectCutout | kRaySceneObjectTreeLod;
		object.Texture = Word(Draw, kTexture);
		object.Sampler = Word(Draw, kSampler);
		object.AlphaRef = asfloat(Word(Draw, kAlphaRef));
		object.Texcoord = float4(0.0f, 0.0f, 1.0f, 1.0f);
		object.Geometry = kRaySceneTreeLodGeometry + a_mesh;
		object.Opacity = 1.0f;
	}
	RWStructuredBuffer<RaySceneObject> objects = ResourceDescriptorHeap[ObjectsIndex];
	objects[FirstRow + a_mesh] = object;
}

[numthreads(64, 1, 1)] void main(uint3 a_id : SV_DispatchThreadID) {
	const uint a_thread = LinearThread(a_id.xy, 64);
	RWStructuredBuffer<Instance> instances = ResourceDescriptorHeap[InstancesIndex];
	if (Mode == kClear) {
		if (a_thread < Most)
			instances[FirstInstance + a_thread] = (Instance)0;
		if (a_thread < Rows)
			WriteRow(a_thread);
		return;
	}
	const uint slot = a_thread / kMaxGroupInstances;
	if (slot >= Word(Draw, kShapeSlots))
		return;
	const DeviceRef shape = DeviceRefAdd(Table(kShapes), slot * kShapeBytes);
	if (a_thread % kMaxGroupInstances >= Word(shape, 16))
		return;
	const uint3 record = DeviceLoad(uint3, DeviceRefAdd(Table(kInstances), a_thread * kInstanceBytes), 4);
	const float scale = f16tof32(record.y >> 16);
	// Hidden where the trees themselves are loaded.
	if (scale <= 0.0f)
		return;
	const uint mesh = Word(shape, 12);
	RWStructuredBuffer<uint> frame = ResourceDescriptorHeap[FrameIndex];
	if (Word(Draw, kTexture) == 0) {
		InterlockedAdd(frame[kWaitingInstancesWord], 1);
		return;
	}
	StructuredBuffer<TreeMesh> meshes = ResourceDescriptorHeap[MeshesIndex];
	uint2 structure = 0;
	if (mesh < Rows)
		structure = meshes[mesh].Structure;
	uint at = Most;
	if (any(structure))
		InterlockedAdd(frame[kTreeLodWord], 1, at);
	if (at >= Most) {
		InterlockedAdd(frame[kMissingInstancesWord], 1);
		return;
	}
	InterlockedAdd(frame[kActiveInstancesWord], 1);
	const float cosine = f16tof32(record.z), sine = f16tof32(record.z >> 16);
	const float3 origin = (asfloat(DeviceLoad(uint3, shape, 4)) - Anchor) + float3(f16tof32(record.x), f16tof32(record.x >> 16), f16tof32(record.y));
	Instance instance;
	instance.Transform[0] = float4(scale * cosine, -scale * sine, 0.0f, origin.x);
	instance.Transform[1] = float4(scale * sine, scale * cosine, 0.0f, origin.y);
	instance.Transform[2] = float4(0.0f, 0.0f, scale, origin.z);
	instance.IdAndMask = (FirstRow + mesh) | (kRaySceneCutout << 24);
	instance.ContributionAndFlags = (kInstanceCullDisable | kInstanceForceNonOpaque) << 24;
	instance.Structure = structure;
	instances[FirstInstance + at] = instance;
}
