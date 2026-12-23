// Drawcall Limit Fix. The ray scene's grass: an instance for each cluster of grass within a radius of the eye, after the object slots'
// (RayGrass.cpp). It reads the tables the grass draws read, through the refs of their draw row.
//
// Grass stands as planted: the vertex stage's wind and Grass Collision are left out, and so is the thinning with distance.
//
// Where more clusters are within the radius than there is room for, whole rings around the eye are left out, the farthest first, so what is
// there does not change from frame to frame.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

#include "Common/DeviceRef.hlsli"
#include "Common/LinearDispatch.hlsli"
#include "Common/RayScene.hlsli"

// Must match GrassSet::Constants in RayGrass.cpp.
cbuffer GrassConstants : register(b0)
{
	uint2 Draw;            // ref: GrassInstances::DrawRow
	uint MeshesIndex;      // StructuredBuffer<GrassMesh>, by grass mesh slot
	uint InstancesIndex;   // RWStructuredBuffer<Instance>
	uint ObjectsIndex;     // RWStructuredBuffer<RaySceneObject>
	uint FrameIndex;       // RWStructuredBuffer<uint>: FrameRow in RayStructures.h
	uint RingsIndex;       // RWStructuredBuffer<uint>: the clusters of each ring, then in the first word how many rings fit
	uint Mode;             // kClear and so on
	uint First;            // the first instance and row that are not an object slot's
	uint Most;             // instances
	uint Buckets;          // rows
	float ComplexThreshold;
	float3 Anchor;
	float Radius;
	float3 Eye;
	uint Padding;
}

static const uint kClear = 0, kCount = 1, kLimit = 2, kPlace = 3;
static const uint kRings = 64;

// Must match MeshSetRow in RayMeshSet.h.
struct GrassMesh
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
static const uint kActiveInstancesWord = 5, kMissingInstancesWord = 6, kWaitingInstancesWord = 7;
static const uint kSurfacesActiveWord = 16, kSurfacesMissingWord = 24;

// GrassLayout.h: DrawRow, then the strides and fields of the rows it names.
static const uint kInstances = 0, kShapes = 8, kBuckets = 16, kMeshes = 24, kOwners = 32;
static const uint kInstanceSlots = 56, kMaxDistSq = 256 + 28;
static const uint kBucketBytes = 224, kMeshBytes = 48, kShapeBytes = 32, kInstanceBytes = 32;
static const uint kNone = 0xFFFFFFFFu;
static const uint kBucketTruePbr = 1u << 0;

DeviceRef Table(uint a_offset) { return DeviceLoad(uint2, DeviceRefAdd(Draw, a_offset), 8); }
uint Word(DeviceRef a_row, uint a_offset) { return DeviceLoad(uint, DeviceRefAdd(a_row, a_offset), 4); }
float2 Halfs(uint a_word) { return float2(f16tof32(a_word & 0xFFFF), f16tof32(a_word >> 16)); }

// Whether the diffuse has a normal map in its lower half, as RunGrass.hlsl tells (DCLFGrassPixelValues).
bool Complex(uint a_texture, uint a_packed)
{
	float3 texel;
	if (a_packed >> 31)
		texel = float3(a_packed & 1023u, (a_packed >> 10) & 1023u, (a_packed >> 20) & 1023u) / 1023.0f;
	else {
		Texture2D<float4> diffuse = ResourceDescriptorHeap[NonUniformResourceIndex(a_texture)];
		uint width, height;
		diffuse.GetDimensions(width, height);
		texel = diffuse.Load(int3(0, height - 1, 0)).xyz;
	}
	const float3 normal = texel * 2.0f - 1.0f;
	return normal.z > 0.0f && abs(length(normal) - 1.0f) < ComplexThreshold;
}

void WriteBucket(uint a_bucket)
{
	RWStructuredBuffer<RaySceneObject> objects = ResourceDescriptorHeap[ObjectsIndex];
	RaySceneObject object = (RaySceneObject)0;
	const DeviceRef bucket = DeviceRefAdd(Table(kBuckets), a_bucket * kBucketBytes);
	const uint slot = Word(bucket, 0);
	if (slot != kNone && Word(bucket, 28) != 0) {
		StructuredBuffer<GrassMesh> meshes = ResourceDescriptorHeap[MeshesIndex];
		const DeviceRef mesh = DeviceRefAdd(Table(kMeshes), slot * kMeshBytes);
		object.Vertices = DeviceLoad(uint2, mesh, 8);
		object.Indices = DeviceLoad(uint2, DeviceRefAdd(mesh, 8), 8);
		object.Layout = meshes[slot].Layout;
		object.Flags = kRaySceneObjectCutout | kRaySceneObjectSways | (kRaySceneSurfaceGrass << kRaySceneObjectSurfaceShift);
		object.Texture = Word(bucket, 32);
		object.Sampler = Word(bucket, 36);
		object.AlphaRef = asfloat(Word(bucket, 44));
		const bool complex = !(Word(bucket, 12) & kBucketTruePbr) && object.Texture != 0 && Complex(object.Texture, Word(bucket, 92));
		object.Texcoord = float4(0.0f, 0.0f, 1.0f, complex ? 0.5f : 1.0f);
		object.Geometry = kRaySceneGrassGeometry + slot;
		object.Opacity = 1.0f;
	}
	objects[First + a_bucket] = object;
}

// A cluster's shape and its place around the eye. False for a free slot, and beyond the radius.
bool Find(uint a_slot, out DeviceRef a_shape, out float a_distance)
{
	a_shape = 0;
	a_distance = 0.0f;
	if (a_slot >= Word(Draw, kInstanceSlots))
		return false;
	const uint owner = Word(Table(kOwners), a_slot * 4);
	if (owner == kNone)
		return false;
	a_shape = DeviceRefAdd(Table(kShapes), owner * kShapeBytes);
	if (Word(a_shape, 20) == 0)
		return false;
	const uint2 position = DeviceLoad(uint2, DeviceRefAdd(Table(kInstances), a_slot * kInstanceBytes), 4);
	const float3 local = float3(Halfs(position.x), f16tof32(position.y & 0xFFFF));
	a_distance = length((asfloat(DeviceLoad(uint3, a_shape, 4)) - Eye) + local);
	return a_distance < Radius && a_distance * a_distance <= asfloat(Word(Draw, kMaxDistSq));
}
uint RingOf(float a_distance) { return min(uint(a_distance / Radius * kRings), kRings - 1); }

void Place(uint a_slot, DeviceRef a_shape)
{
	const uint bucketIndex = Word(a_shape, 12);
	if (bucketIndex >= Buckets)
		return;
	const DeviceRef bucket = DeviceRefAdd(Table(kBuckets), bucketIndex * kBucketBytes);
	const uint slot = Word(bucket, 0);
	RWStructuredBuffer<uint> frame = ResourceDescriptorHeap[FrameIndex];
	if (slot == kNone || Word(bucket, 28) == 0 || Word(bucket, 32) == 0) {
		InterlockedAdd(frame[kWaitingInstancesWord], 1);
		return;
	}
	StructuredBuffer<GrassMesh> meshes = ResourceDescriptorHeap[MeshesIndex];
	const uint2 structure = meshes[slot].Structure;
	if (!any(structure)) {
		InterlockedAdd(frame[kMissingInstancesWord], 1);
		InterlockedAdd(frame[kSurfacesMissingWord + kRaySceneSurfaceGrass], 1);
		return;
	}
	uint at;
	InterlockedAdd(frame[kSurfacesActiveWord + kRaySceneSurfaceGrass], 1, at);
	if (at >= Most)
		return;
	InterlockedAdd(frame[kActiveInstancesWord], 1);
	const DeviceRef record = DeviceRefAdd(Table(kInstances), a_slot * kInstanceBytes);
	const uint4 raw0 = DeviceLoad(uint4, record, 4), raw1 = DeviceLoad(uint4, DeviceRefAdd(record, 16), 4);
	const float3 local = float3(Halfs(raw0.x), f16tof32(raw0.y & 0xFFFF));
	// RunGrass.hlsl's GetMSPosition.
	const float3 rows[3] = { float3(Halfs(raw0.z), f16tof32(raw0.w & 0xFFFF)), float3(Halfs(raw1.x), f16tof32(raw1.y & 0xFFFF)),
		float3(f16tof32(raw1.z & 0xFFFF), f16tof32(raw0.w >> 16), f16tof32(raw1.y >> 16)) };
	const float3 scale = 1.0f + f16tof32(raw1.z >> 16) * asfloat(DeviceLoad(uint3, DeviceRefAdd(bucket, 80), 4));
	const float3 origin = (asfloat(DeviceLoad(uint3, a_shape, 4)) - Anchor) + local;
	Instance instance;
	[unroll] for (uint i = 0; i < 3; ++i)
		instance.Transform[i] = float4(rows[i] * scale, origin[i]);
	instance.IdAndMask = (First + bucketIndex) | (kRaySceneGrass << 24);
	instance.ContributionAndFlags = (kInstanceCullDisable | kInstanceForceNonOpaque) << 24;
	instance.Structure = structure;
	RWStructuredBuffer<Instance> instances = ResourceDescriptorHeap[InstancesIndex];
	instances[First + at] = instance;
}

[numthreads(64, 1, 1)] void main(uint3 a_id : SV_DispatchThreadID) {
	const uint a_thread = LinearThread(a_id.xy, 64);
	RWStructuredBuffer<uint> rings = ResourceDescriptorHeap[RingsIndex];
	if (Mode == kClear) {
		RWStructuredBuffer<Instance> instances = ResourceDescriptorHeap[InstancesIndex];
		if (a_thread < Most)
			instances[First + a_thread] = (Instance)0;
		if (a_thread < kRings)
			rings[a_thread] = 0;
		if (a_thread < Buckets)
			WriteBucket(a_thread);
		return;
	}
	if (Mode == kLimit) {
		if (a_thread != 0)
			return;
		uint fit = 0, sum = 0;
		[loop] for (; fit < kRings; ++fit)
		{
			sum += rings[fit];
			if (sum > Most)
				break;
		}
		rings[0] = fit;
		return;
	}
	DeviceRef shape;
	float distance;
	if (!Find(a_thread, shape, distance))
		return;
	if (Mode == kCount) {
		InterlockedAdd(rings[RingOf(distance)], 1);
		return;
	}
	if (RingOf(distance) < rings[0])
		Place(a_thread, shape);
}
