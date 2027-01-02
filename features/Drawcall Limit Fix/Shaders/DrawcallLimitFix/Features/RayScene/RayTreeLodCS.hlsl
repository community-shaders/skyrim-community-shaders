// The ray scene's tree LOD: an instance for each tree, after the object slots' and the grass's (RayTreeLod.cpp), from the tables the tree LOD
// draws read. The trees stand as DistantTree.hlsl places them, without Tree Wind.
//

#include "Common/DeviceRef.hlsli"
#include "Common/LinearDispatch.hlsli"
#include "Common/RayScene.hlsli"
#include "DrawcallLimitFix/Features/RayScene/RayInstance.hlsli"

// Must match TreeLodSet::Constants in RayTreeLod.cpp.
cbuffer TreeLodConstants : register(b0)
{
	uint2 Draw;           // ref: TreeInstances::DrawRow
	uint MeshesIndex;     // StructuredBuffer<Mesh>, by geometry
	uint InstancesIndex;  // RWStructuredBuffer<Instance>
	uint ObjectsIndex;    // RWStructuredBuffer<RaySceneObject>
	uint FrameIndex;      // RWStructuredBuffer<uint>: FrameRow in RayStructures.h
	uint Mode;            // kClear or kPlace
	uint Most;            // instances
	uint FirstInstance;
	uint FirstRow;
	uint Rows;            // a mesh each
	uint AddressesIndex;  // StructuredBuffer<uint2>, by geometry
	float3 Anchor;
	uint Padding;
}

static const uint kClear = 0;  // Mirrors TreeLodSet::Mode::kClear

// TreeInstancesLayout.h: DrawRow, then the rows it names.
static const uint kInstances = 0;           // Mirrors offsetof(TreeInstances::DrawRow, instances)
static const uint kShapes = 8;              // Mirrors offsetof(TreeInstances::DrawRow, shapes)
static const uint kMeshes = 16;             // Mirrors offsetof(TreeInstances::DrawRow, meshes)
static const uint kTexture = 32;            // Mirrors offsetof(TreeInstances::DrawRow, textureIndex)
static const uint kSampler = 36;            // Mirrors offsetof(TreeInstances::DrawRow, samplerIndex)
static const uint kAlphaRef = 40;           // Mirrors offsetof(TreeInstances::DrawRow, alphaRef)
static const uint kShapeSlots = 44;         // Mirrors offsetof(TreeInstances::DrawRow, shapeSlots)
static const uint kShapeBytes = 32;         // Mirrors sizeof(TreeInstances::ShapeRow)
static const uint kInstanceBytes = 32;      // Mirrors sizeof(TreeInstances::Instance)
static const uint kMeshBytes = 32;          // Mirrors sizeof(TreeInstances::MeshRow)
static const uint kMaxGroupInstances = 75;  // Mirrors TreeInstances::kMaxGroupInstances

DeviceRef Table(uint a_offset) { return DeviceLoad(uint2, DeviceRefAdd(Draw, a_offset), 8); }
uint Word(DeviceRef a_row, uint a_offset) { return DeviceLoad(uint, DeviceRefAdd(a_row, a_offset), 4); }

void WriteRow(uint a_mesh)
{
	RaySceneObject object = (RaySceneObject)0;
	StructuredBuffer<Mesh> meshes = ResourceDescriptorHeap[MeshesIndex];
	StructuredBuffer<uint2> addresses = ResourceDescriptorHeap[AddressesIndex];
	const uint geometry = kRaySceneTreeLodGeometry + a_mesh;
	// Without a structure no instance names the row.
	if (any(addresses[geometry]) && Word(Draw, kShapeSlots) != 0) {
		const DeviceRef mesh = DeviceRefAdd(Table(kMeshes), a_mesh * kMeshBytes);
		object.Vertices = DeviceLoad(uint2, mesh, 8);
		object.Indices = DeviceLoad(uint2, DeviceRefAdd(mesh, 8), 8);
		object.Layout = meshes[geometry].Layout;
		object.Flags = kRaySceneObjectCutout | kRaySceneObjectTreeLod;
		object.Texture = Word(Draw, kTexture);
		object.Sampler = Word(Draw, kSampler);
		object.AlphaRef = asfloat(Word(Draw, kAlphaRef));
		object.Texcoord = float4(0.0f, 0.0f, 1.0f, 1.0f);
		object.Geometry = geometry;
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
	StructuredBuffer<uint2> addresses = ResourceDescriptorHeap[AddressesIndex];
	uint2 structure = 0;
	if (mesh < Rows)
		structure = addresses[kRaySceneTreeLodGeometry + mesh];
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
