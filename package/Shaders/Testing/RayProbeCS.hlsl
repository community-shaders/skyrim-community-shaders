// The ray scene's probe (Testing/RayProbe.cpp): a camera ray through the centre pixel of every 8x8 tile, and a count of those that hit.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

#include "Common/RayScene.hlsli"

// Must match ProbeBlock in RayProbe.cpp.
cbuffer ProbeBlock : register(b0)
{
	uint FrameIndex;    // RayScene::Frame
	uint ResultsIndex;  // RWStructuredBuffer<uint>
	uint LatchIndex;    // ByteAddressBuffer
	uint LatchOffset;   // of the ProbeValues
}

// Must match ProbeValues in RayProbe.cpp.
struct ProbeValues
{
	float4 ClipToEye[4];  // by rows: clip space to world space around the eye
	float3 Eye;           // in the world
	uint SkipAnchor;      // 1: leave out the step to the anchor, so the check must fail
	uint2 Size;
	uint2 Padding;
};

// Words of the results. Must match RayProbe.cpp.
static const uint kSceneStamp = 0;
static const uint kRays = 1;
static const uint kHits = 2;
static const uint kWords = 4;

[numthreads(1, 1, 1)] void Begin() {
	RWStructuredBuffer<uint> results = ResourceDescriptorHeap[ResultsIndex];
	for (uint i = 0; i < kWords; ++i)
		results[i] = 0;
	results[kSceneStamp] = RayScene_Load(FrameIndex).Stamp;
}

[numthreads(8, 8, 1)] void Trace(uint2 a_tile : SV_DispatchThreadID) {
	ByteAddressBuffer latch = ResourceDescriptorHeap[LatchIndex];
	const ProbeValues values = latch.Load<ProbeValues>(LatchOffset);
	const uint2 pixel = a_tile * 8 + 4;
	if (any(pixel >= values.Size))
		return;
	const float2 uv = (pixel + 0.5f) / values.Size;
	const float4 clip = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
	const float4 position = float4(dot(values.ClipToEye[0], clip), dot(values.ClipToEye[1], clip), dot(values.ClipToEye[2], clip), dot(values.ClipToEye[3], clip));
	const float3 start = position.xyz / position.w;
	const float nearest = length(start);

	const RaySceneFrame scene = RayScene_Load(FrameIndex);
	const float3 origin = values.SkipAnchor ? values.Eye : RayScene_ToAnchor(scene, values.Eye);
	RaySceneHit found;
	const bool hit = RayScene_Trace(scene, RayScene_Ray(origin, start / nearest, nearest, 1.0e6f), RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0.001f, found);

	RWStructuredBuffer<uint> results = ResourceDescriptorHeap[ResultsIndex];
	InterlockedAdd(results[kRays], 1);
	if (hit)
		InterlockedAdd(results[kHits], 1);
}
