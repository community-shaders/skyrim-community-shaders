// The ray scene's grass: an instance for each cluster of grass within a radius of the eye, after the object slots' (RayGrass.cpp), from the
// tables the grass draws read. It stands as planted, without wind, Grass Collision and the thinning with distance.
// Where more clusters are in the radius than there is room for, whole rings around the eye are left out, the farthest first, so what is there
// does not change from frame to frame.
//

#include "Common/DeviceRef.hlsli"
#include "Common/LinearDispatch.hlsli"
#include "Common/RayScene.hlsli"
#include "DrawcallLimitFix/Features/Grass/GrassLayout.hlsli"
#include "DrawcallLimitFix/Features/RayScene/RayInstance.hlsli"

// Must match GrassSet::Constants in RayGrass.cpp.
cbuffer GrassConstants : register(b0)
{
	uint2 Draw;           // ref: GrassInstances::DrawRow
	uint MeshesIndex;     // StructuredBuffer<Mesh>, by geometry
	uint InstancesIndex;  // RWStructuredBuffer<Instance>
	uint ObjectsIndex;    // RWStructuredBuffer<RaySceneObject>
	uint FrameIndex;      // RWStructuredBuffer<uint>: FrameRow in RayStructures.h
	uint RingsIndex;      // RWStructuredBuffer<uint>: the clusters of each ring, then in the first word how many rings fit
	uint Mode;            // kClear and so on
	uint First;           // the first instance and row that are not an object slot's
	uint Most;            // instances
	uint Buckets;         // rows
	float ComplexThreshold;
	float3 Anchor;
	float Radius;
	float3 Eye;
	uint AddressesIndex;  // StructuredBuffer<uint2>, by geometry
}

static const uint kClear = 0;   // Mirrors GrassSet::Mode::kClear
static const uint kCount = 1;   // Mirrors Mode::kCount
static const uint kLimit = 2;   // Mirrors kLimit
static const uint kPlace = 3;   // Mirrors GrassSet::Mode::kPlace
static const uint kRings = 64;  // Mirrors kGrassRings

DrawRow Tables() { return DeviceLoad(DrawRow, Draw); }
ShapeRow ShapeAt(uint a_slot) { return DeviceLoad(ShapeRow, DeviceRefAdd(Tables().shapes, a_slot * sizeof(ShapeRow))); }
BucketEntry BucketAt(uint a_bucket) { return DeviceLoad(BucketEntry, DeviceRefAdd(Tables().buckets, a_bucket * sizeof(BucketEntry))); }
float2 Halfs(uint a_word) { return float2(f16tof32(a_word & 0xFFFF), f16tof32(a_word >> 16)); }

// A normal map in its lower half, as RunGrass.hlsl tells (DCLFGrassPixelValues).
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
	const BucketEntry bucket = BucketAt(a_bucket);
	const uint slot = bucket.row.mesh[0];
	if (slot != kNoMesh && bucket.row.instanceCount != 0) {
		StructuredBuffer<Mesh> meshes = ResourceDescriptorHeap[MeshesIndex];
		const MeshRow mesh = DeviceLoad(MeshRow, DeviceRefAdd(Tables().meshes, slot * sizeof(MeshRow)));
		object.Vertices = mesh.vertexRef;
		object.Indices = mesh.indexRef;
		object.Layout = meshes[kRaySceneGrassGeometry + slot].Layout;
		object.Flags = kRaySceneObjectCutout | kRaySceneObjectSways | (kRaySceneSurfaceGrass << kRaySceneObjectSurfaceShift);
		// The full mesh's.
		object.Texture = bucket.textures[0].diffuseIndex;
		object.Sampler = bucket.row.depthSampler;
		object.AlphaRef = bucket.row.alphaRef;
		const bool complex = !(bucket.row.flags & kBucketTruePbr) && object.Texture != 0 && Complex(object.Texture, bucket.textures[0].layoutTexel);
		object.Texcoord = float4(0.0f, 0.0f, 1.0f, complex ? 0.5f : 1.0f);
		object.Geometry = kRaySceneGrassGeometry + slot;
		object.Opacity = 1.0f;
	}
	objects[First + a_bucket] = object;
}

// False for a free slot, whose owner word can be an old one or undefined memory, and beyond the radius.
bool Find(uint a_slot, out ShapeRow a_shape, out float a_distance)
{
	a_shape = (ShapeRow)0;
	a_distance = 0.0f;
	const DrawRow draw = Tables();
	if (a_slot >= draw.instanceSlots)
		return false;
	const uint owner = DeviceLoad(uint, DeviceRefAdd(draw.owners, a_slot * 4));
	if (owner >= draw.shapeSlots)
		return false;
	a_shape = ShapeAt(owner);
	if (a_slot - a_shape.firstInstance >= a_shape.count)
		return false;
	const uint2 position = DeviceLoad(uint2, DeviceRefAdd(draw.instances, a_slot * kInstanceBytes));
	const float3 local = float3(Halfs(position.x), f16tof32(position.y & 0xFFFF));
	a_distance = length((a_shape.origin - Eye) + local);
	return a_distance < Radius && a_distance * a_distance <= draw.cull.maxDistSq;
}
uint RingOf(float a_distance) { return min(uint(a_distance / Radius * kRings), kRings - 1); }

void Place(uint a_slot, ShapeRow a_shape)
{
	const uint bucketIndex = a_shape.bucket;
	if (bucketIndex >= Buckets)
		return;
	const BucketEntry bucket = BucketAt(bucketIndex);
	const uint slot = bucket.row.mesh[0];
	RWStructuredBuffer<uint> frame = ResourceDescriptorHeap[FrameIndex];
	if (slot == kNoMesh || bucket.row.instanceCount == 0 || bucket.textures[0].diffuseIndex == 0) {
		InterlockedAdd(frame[kWaitingInstancesWord], 1);
		return;
	}
	StructuredBuffer<uint2> addresses = ResourceDescriptorHeap[AddressesIndex];
	const uint2 structure = slot < kRaySceneTreeLodGeometry ? addresses[kRaySceneGrassGeometry + slot] : 0;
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
	const DeviceRef record = DeviceRefAdd(Tables().instances, a_slot * kInstanceBytes);
	const uint4 raw0 = DeviceLoad(uint4, record, 4), raw1 = DeviceLoad(uint4, DeviceRefAdd(record, 16), 4);
	const float3 local = float3(Halfs(raw0.x), f16tof32(raw0.y & 0xFFFF));
	// The instance's rotation and scale, as RunGrass.hlsl applies them.
	const float3 rows[3] = { float3(Halfs(raw0.z), f16tof32(raw0.w & 0xFFFF)), float3(Halfs(raw1.x), f16tof32(raw1.y & 0xFFFF)),
		float3(f16tof32(raw1.z & 0xFFFF), f16tof32(raw0.w >> 16), f16tof32(raw1.y >> 16)) };
	const float3 scale = 1.0f + f16tof32(raw1.z >> 16) * bucket.row.scaleMask;
	const float3 origin = (a_shape.origin - Anchor) + local;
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
	ShapeRow shape;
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
