// Drawcall Limit Fix. The ray scene's instances: one per object slot, from the rows this frame's depth pass draws with (RayPasses.cpp),
// and the object's row for the shaders that trace (Common/RayScene.hlsli).
//
// Instance i is object slot i. A slot the ray scene does not hold, whose structure is not built yet, or that is hidden, gets no bottom
// level structure, which makes it inactive. So does a cutout whose texture is not loaded, which the depth pass does not draw either.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

#include "Common/DCLFPlacement.hlsli"
#include "Common/DeviceRef.hlsli"
#include "Common/RayScene.hlsli"

// Must match InstanceConstants in RayPasses.cpp.
cbuffer InstanceConstants : register(b0)
{
	uint RowsIndex;        // StructuredBuffer<uint2>, by object slot
	uint AddressesIndex;   // StructuredBuffer<uint2>, by geometry
	uint PlacementsIndex;  // StructuredBuffer<DCLFPlacement>, by object slot
	uint InstancesIndex;   // RWStructuredBuffer<Instance>
	float3 Anchor;
	uint FrameIndex;  // RWStructuredBuffer<uint>: FrameRow in RayStructures.h
	float3 InstanceAnchor;
	uint ObjectCount;
	uint Stamp;
	uint Begin;            // 1: write the frame row, 0: write the instances
	uint MeshesIndex;      // StructuredBuffer<Mesh>, by geometry
	uint ObjectsOutIndex;  // RWStructuredBuffer<RaySceneObject>, by object slot
	uint2 MaterialRows;    // refs: the installed material rows, and the frame's copy of the animated ones
	uint2 AnimatedRows;
	uint AnimatedCount;
	uint TlasIndex;     // for the frame row
	uint ObjectsIndex;  // likewise: the objects' SRV
	uint TestFlags;     // kTest*
}

// The APIs' instance layout.
struct Instance
{
	float4 Transform[3];
	uint IdAndMask;
	uint ContributionAndFlags;
	uint2 Structure;
};

// Must match MeshRow in RayRegistry.h.
struct Mesh
{
	uint2 Vertices, Indices;
	uint Layout;
	uint3 Padding;
};

// A row's first word: its geometry's index plus one, or 0, and flags. Its second: the material slot, a flag, and the alpha threshold in the top
// byte.
static const uint kGeometryMask = 0x00FFFFFF;
static const uint kCutout = 1u << 30;
static const uint kTwoSided = 1u << 31;
static const uint kVertexAlpha = 1u << 23;
static const uint kMaterialSlotMask = 0x007FFFFF;

static const uint kInstanceCullDisable = 1u << 0;
static const uint kInstanceFrontCounterClockwise = 1u << 1;
static const uint kInstanceForceNonOpaque = 1u << 3;

static const uint kActiveInstancesWord = 5;
static const uint kMissingInstancesWord = 6;
static const uint kWaitingInstancesWord = 7;
static const uint kMovingInstancesWord = 10;

static const uint kTestSkipAlpha = 1u << 0;  // cutouts are solid
static const uint kTestLateMovers = 1u << 1;  // moving objects are where they were a frame ago

static const uint kMaterialRowBytes = 1024;
static const uint kMaterialRowTexcoord = 32;
static const uint kMaterialRowHeader = 768;

[numthreads(64, 1, 1)] void main(uint a_slot : SV_DispatchThreadID) {
	RWStructuredBuffer<uint> frame = ResourceDescriptorHeap[FrameIndex];
	if (Begin) {
		if (a_slot < 16)
			frame[a_slot] = 0;
		if (a_slot == 0) {
			frame[0] = asuint(Anchor.x);
			frame[1] = asuint(Anchor.y);
			frame[2] = asuint(Anchor.z);
			frame[3] = ObjectCount;
			frame[4] = Stamp;
			frame[8] = TlasIndex;
			frame[9] = ObjectsIndex;
		}
		return;
	}
	if (a_slot >= ObjectCount)
		return;
	StructuredBuffer<uint2> rows = ResourceDescriptorHeap[RowsIndex];
	RWStructuredBuffer<Instance> instances = ResourceDescriptorHeap[InstancesIndex];
	RWStructuredBuffer<RaySceneObject> objects = ResourceDescriptorHeap[ObjectsOutIndex];
	Instance instance = (Instance)0;
	const uint2 row = rows[a_slot];
	if (row.x & kGeometryMask) {
		StructuredBuffer<uint2> addresses = ResourceDescriptorHeap[AddressesIndex];
		StructuredBuffer<DCLFPlacement> placements = ResourceDescriptorHeap[PlacementsIndex];
		StructuredBuffer<Mesh> meshes = ResourceDescriptorHeap[MeshesIndex];
		const uint geometry = (row.x & kGeometryMask) - 1;
		const uint2 structure = addresses[geometry];
		const DCLFPlacement placement = placements[a_slot];
		const bool shown = placement.Bound.w >= 0.0f;
		const bool cutout = (row.x & kCutout) != 0;

		const Mesh mesh = meshes[geometry];
		RaySceneObject object;
		object.Vertices = mesh.Vertices;
		object.Indices = mesh.Indices;
		object.Layout = mesh.Layout;
		object.Geometry = geometry;
		object.Material = row.y & kMaterialSlotMask;
		object.AlphaRef = (row.y >> 24) / 255.0f;
		object.Padding = 0;
		// A row a frame patch writes is read from the frame's copy, as the draws do (DCLFObjects.hlsli, DCLFSequenceRows).
		DeviceRef material = DeviceRefAdd(MaterialRows, object.Material * kMaterialRowBytes);
		const uint animated = DeviceLoadUniform(uint, DeviceRefAdd(material, kMaterialRowHeader));
		if (animated < AnimatedCount)
			material = DeviceRefAdd(AnimatedRows, animated * kMaterialRowBytes);
		object.Texcoord = asfloat(DeviceLoad(uint4, DeviceRefAdd(material, kMaterialRowTexcoord)));
		object.Texture = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowHeader + 16));
		object.Sampler = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowHeader + 80));
		bool moving = false;
		[unroll] for (uint r = 0; r < 3; ++r)
			moving = moving || any(placement.World[r] != placement.PreviousWorld[r]);
		object.Flags = (cutout ? kRaySceneObjectCutout : 0) | ((row.y & kVertexAlpha) ? kRaySceneObjectVertexAlpha : 0) | (moving ? kRaySceneObjectMoving : 0);
		objects[a_slot] = object;

		const bool waiting = cutout && object.Texture == 0;
		if (shown && waiting)
			InterlockedAdd(frame[kWaitingInstancesWord], 1);
		if (shown && !waiting && !any(structure))
			InterlockedAdd(frame[kMissingInstancesWord], 1);
		if (shown && !waiting && any(structure)) {
			const bool late = moving && (TestFlags & kTestLateMovers);
			float4 world[3];
			[unroll] for (uint i = 0; i < 3; ++i) {
				world[i] = late ? placement.PreviousWorld[i] : placement.World[i];
				instance.Transform[i] = float4(world[i].xyz, world[i].w - InstanceAnchor[i]);
			}
			// Rays tell front from back in the mesh's own space, the rasterizer on the screen: a mirrored object differs.
			const bool mirrored = dot(world[0].xyz, cross(world[1].xyz, world[2].xyz)) < 0.0f;
			uint flags = ((row.x & kTwoSided) ? kInstanceCullDisable : 0) | (mirrored ? kInstanceFrontCounterClockwise : 0);
			// Structures are built opaque, because objects with and without holes share a mesh's.
			if (cutout && !(TestFlags & kTestSkipAlpha))
				flags |= kInstanceForceNonOpaque;
			instance.IdAndMask = (cutout ? kRaySceneCutout : kRaySceneOpaque) << 24;
			instance.ContributionAndFlags = flags << 24;
			instance.Structure = structure;
			InterlockedAdd(frame[kActiveInstancesWord], 1);
			if (moving)
				InterlockedAdd(frame[kMovingInstancesWord], 1);
		}
	}
	instances[a_slot] = instance;
}
