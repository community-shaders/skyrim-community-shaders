// Drawcall Limit Fix. The ray scene's smoke check: four rays into a small top level structure whose hits are known (RaySmoke.cpp).
//
// The structure has three instances of one quad, ten units apart along x: one that faces the rays, one with no bottom level
// structure, and one turned so that its back faces the rays. Ray 3 passes where there is no instance. Each ray is traced twice,
// culling back faces and not culling, so the culled instance is known to be there.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

// Must match SmokeConstants in RaySmoke.cpp.
cbuffer SmokeConstants : register(b0)
{
	uint TlasIndex;     // RaytracingAccelerationStructure
	uint ResultsIndex;  // RWStructuredBuffer<uint>
	uint Stamp;         // the run, written behind the results
	uint Padding0;
}

static const uint kRays = 4;
static const uint kRayWords = 8;

// Hit, instance id, front face, distance.
uint4 Trace(uint a_flags, float a_x)
{
	RaytracingAccelerationStructure scene = ResourceDescriptorHeap[TlasIndex];
	RayDesc ray;
	ray.Origin = float3(a_x + 0.25f, 0.25f, -2.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.0f;
	ray.TMax = 100.0f;
	RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
	query.TraceRayInline(scene, a_flags, 0xFF, ray);
	query.Proceed();
	if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
		return 0;
	return uint4(1, query.CommittedInstanceID(), query.CommittedTriangleFrontFace() ? 1 : 0, asuint(query.CommittedRayT()));
}

[numthreads(4, 1, 1)] void main(uint a_ray : SV_DispatchThreadID) {
	RWStructuredBuffer<uint> results = ResourceDescriptorHeap[ResultsIndex];
	const float x = 10.0f * a_ray;
	const uint4 culled = Trace(RAY_FLAG_CULL_BACK_FACING_TRIANGLES, x);
	const uint4 both = Trace(RAY_FLAG_NONE, x);
	for (uint i = 0; i < 4; ++i) {
		results[a_ray * kRayWords + i] = culled[i];
		results[a_ray * kRayWords + 4 + i] = both[i];
	}
	if (a_ray == 0)
		results[kRays * kRayWords] = Stamp;
}
