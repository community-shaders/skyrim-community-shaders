// Drawcall Limit Fix. The ray scene's agreement check: a ray through every pixel of the depth pass, compared with the depth it left
// (RayAgreement.cpp).
//
// match: ray and raster found the same surface. front: the ray hit something nearer, which the raster does not have there. edge: the
// same, but a neighbouring pixel has that surface, so the two only disagree about which pixels its silhouette covers. rasterOnly: the
// raster has something nearer, which the ray scene does not hold.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

// Must match AgreementConstants in RayAgreement.cpp.
cbuffer AgreementConstants : register(b0)
{
	float4 ClipToEye[4];  // by rows: clip space to world space around the eye
	float3 Eye;           // relative to the anchor
	uint TlasIndex;
	uint2 Size;
	uint DepthIndex;    // Texture2D<float>
	uint ResultsIndex;  // RWStructuredBuffer<uint>
	uint Stamp;
	float NearDistance;
	uint Begin;  // 1: clear the results, 0: trace
	uint FrameIndex;  // StructuredBuffer<uint>: FrameRow in RayStructures.h
}

// Words of the results. Must match RayAgreement.cpp.
static const uint kStamp = 0;
static const uint kPixels = 1;
static const uint kMatch = 2;
static const uint kFront = 3;
static const uint kEdge = 4;
static const uint kRasterOnly = 5;
static const uint kSky = 6;
static const uint kNearPixels = 7;
static const uint kNearMatch = 8;
static const uint kSamples = 9;
static const uint kActiveInstances = 10;
static const uint kMissingInstances = 11;
static const uint kCounters = 16;
static const uint kSampleCount = 8;
static const uint kSampleWords = 4;

float3 EyeRelative(float2 a_ndc, float a_depth)
{
	const float4 clip = float4(a_ndc, a_depth, 1.0f);
	const float4 position = float4(dot(ClipToEye[0], clip), dot(ClipToEye[1], clip), dot(ClipToEye[2], clip), dot(ClipToEye[3], clip));
	return position.xyz / position.w;
}

float2 NdcOf(int2 a_pixel)
{
	const float2 uv = (a_pixel + 0.5f) / Size;
	return float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
}

[numthreads(8, 8, 1)] void main(uint2 a_pixel : SV_DispatchThreadID) {
	RWStructuredBuffer<uint> results = ResourceDescriptorHeap[ResultsIndex];
	if (Begin) {
		const uint word = a_pixel.y * 8 + a_pixel.x;
		if (word < kCounters + kSampleCount * kSampleWords)
			results[word] = word == kStamp ? Stamp : 0;
		if (word == kActiveInstances || word == kMissingInstances) {
			StructuredBuffer<uint> frame = ResourceDescriptorHeap[FrameIndex];
			results[word] = frame[5 + word - kActiveInstances];
		}
		return;
	}
	if (any(a_pixel >= Size))
		return;
	Texture2D<float> depths = ResourceDescriptorHeap[DepthIndex];
	RaytracingAccelerationStructure scene = ResourceDescriptorHeap[TlasIndex];
	const float depth = depths[a_pixel];
	const float2 ndc = NdcOf(a_pixel);
	// The raster clips at the near plane, so the ray starts there.
	const float3 start = EyeRelative(ndc, 0.0f);
	const float3 direction = normalize(start);
	RayDesc ray;
	ray.Origin = Eye;
	ray.Direction = direction;
	ray.TMin = length(start);
	ray.TMax = 1.0e6f;
	RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
	query.TraceRayInline(scene, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0xFF, ray);
	query.Proceed();
	const bool hit = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	const float t = hit ? query.CommittedRayT() : 0.0f;
	const bool sky = depth >= 1.0f;

	InterlockedAdd(results[kPixels], 1);
	if (sky && !hit) {
		InterlockedAdd(results[kSky], 1);
		return;
	}
	const float raster = sky ? 1.0e30f : dot(EyeRelative(ndc, depth), direction);
	// What a step of a 24-bit depth is worth at this distance, and the transforms' rounding.
	const float kStep = 2.0f / 16777216.0f;
	const float tolerance = sky ? 0.0f : 0.5f + 0.001f * raster + abs(dot(EyeRelative(ndc, min(depth + kStep, 1.0f)), direction) - dot(EyeRelative(ndc, max(depth - kStep, 0.0f)), direction));
	const bool isNear = raster < NearDistance;
	if (isNear)
		InterlockedAdd(results[kNearPixels], 1);
	if (hit && !sky && abs(t - raster) <= tolerance) {
		InterlockedAdd(results[kMatch], 1);
		if (isNear)
			InterlockedAdd(results[kNearMatch], 1);
		return;
	}
	if (!hit || t > raster) {
		InterlockedAdd(results[kRasterOnly], 1);
		return;
	}
	[loop] for (int i = 0; i < 9; ++i) {
		const int2 neighbour = int2(a_pixel) + int2(i % 3 - 1, i / 3 - 1);
		if (i == 4 || any(neighbour < 0) || any(neighbour >= int2(Size)))
			continue;
		const float other = depths[neighbour];
		if (other < 1.0f && abs(length(EyeRelative(NdcOf(neighbour), other)) - t) <= 1.0f + 0.02f * t) {
			InterlockedAdd(results[kEdge], 1);
			return;
		}
	}
	InterlockedAdd(results[kFront], 1);
	uint index;
	InterlockedAdd(results[kSamples], 1, index);
	if (index < kSampleCount) {
		const uint base = kCounters + index * kSampleWords;
		results[base] = a_pixel.x | (a_pixel.y << 16);
		results[base + 1] = query.CommittedInstanceIndex();
		results[base + 2] = asuint(t);
		results[base + 3] = asuint(sky ? -1.0f : raster);
	}
}
