// Drawcall Limit Fix. The ray scene's agreement check: a ray through every pixel of the depth pass, compared with the depth it left
// (RayAgreement.cpp).
//
// match: ray and raster found the same surface. front: the ray hit something nearer, which the raster does not have there. edge: the
// same, but a neighbouring pixel has that surface, so the two only disagree about which pixels its silhouette covers. rasterOnly: the
// raster has something nearer, which the ray scene does not hold. alphaEdge: one of the two found a cutout and the other did not, within
// a texel of the edge of a hole. The raster picks its mip per pixel quad and filters along the slope, a ray does neither.
//
// skinEdge: an edge pixel whose ray hit a skin or a face. A pose that is a frame off shows there first. swayEdge: likewise, or an
// alphaEdge pixel, of a tree.
//
// fading: the ray hit an object that is fading, which the raster blends in later without writing depth. It says nothing about either.
//
// foreign: the hit is on a kind of surface a ray must ask for (kRaySceneSurface*), which this ray did not.
//
// With a kind of surface asked for, each pixel has a second ray that looks for it alone. The hits nothing hides are counted, and those at
// the place the object's row gives the triangle they name: the draws of every kind use the same rows and vertices. The first person's
// arms are in the depth, so their hits are also compared with it.
//
// The rays through the centre of every 8x8 tile are counted apart, for a consumer to compare its own with (Testing/RayProbe.cpp).
//
// Only the native path has ray queries, so this shader builds with DXC alone.

#include "Common/DCLFPlacement.hlsli"
#include "Common/RayScene.hlsli"

// Must match AgreementConstants in RayAgreement.cpp.
cbuffer AgreementConstants : register(b0)
{
	float4 ClipToEye[4];   // by rows: clip space to world space around the eye
	float3 Eye;            // relative to the anchor
	uint PlacementsIndex;  // StructuredBuffer<DCLFPlacement>, by object slot
	uint2 Size;
	uint DepthIndex;    // Texture2D<float>
	uint ResultsIndex;  // RWStructuredBuffer<uint>
	uint Stamp;
	float NearDistance;
	uint Begin;       // 1: clear the results, 0: trace
	uint FrameIndex;  // RayScene::Frame
	uint Surface;     // kRaySceneSurface*, or 0 for no second ray. The first person's rays are from its own camera, and have no first ray.
	float DepthRange; // the largest depth of the camera's viewport. The main one's is a little less than 1.
	uint2 Padding;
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
static const uint kWaitingInstances = 12;
static const uint kMovingInstances = 13;
static const uint kAlphaEdge = 14;
static const uint kCutoutMatch = 15;
static const uint kMovingPixels = 16;
static const uint kMovingMatch = 17;
static const uint kTileRays = 18;
static const uint kTileHits = 19;
static const uint kFadingPixels = 20;
static const uint kRangedMatch = 21;
static const uint kLodPixels = 22;
static const uint kLodMatch = 23;
static const uint kSkinPixels = 24;
static const uint kSkinMatch = 25;
static const uint kSkinEdge = 26;
static const uint kSwayPixels = 27;
static const uint kSwayMatch = 28;
static const uint kSwayEdge = 29;
static const uint kLandPixels = 30;
static const uint kLandMatch = 31;
static const uint kForeign = 32;
static const uint kSurfacePixels = 33;
static const uint kSurfacePlaced = 34;
static const uint kSurfaceMatch = 35;
static const uint kSurfaceNormals = 36;
static const uint kSurfaceOpacity = 37;
static const uint kSurfaceRaster = 38;
static const uint kSurfaceActive = 39;
static const uint kSurfaceMissing = 40;
static const uint kTreeLodPixels = 41;
static const uint kTreeLodMatch = 42;
static const uint kTreeLodActive = 43;
static const uint kTreeLodFront = 44;
static const uint kCounters = 48;
static const uint kSampleCount = 8;
static const uint kSampleWords = 5;
static const float kGrassBound = 24.0f;

// a_depth: as the depth buffer has it, between 0 and DepthRange.
float3 EyeRelative(float2 a_ndc, float a_depth)
{
	const float4 clip = float4(a_ndc, a_depth / DepthRange, 1.0f);
	const float4 position = float4(dot(ClipToEye[0], clip), dot(ClipToEye[1], clip), dot(ClipToEye[2], clip), dot(ClipToEye[3], clip));
	return position.xyz / position.w;
}

float2 NdcOf(int2 a_pixel)
{
	const float2 uv = (a_pixel + 0.5f) / Size;
	return float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
}

// Whether a cutout has the edge of a hole within a texel or a mip of the hit. The rasterizer's sampler picks its mip another way, and where a
// thin cutout is blurred, a part of a mip decides.
bool AtHoleEdge(RaySceneFrame a_scene, RaySceneHit a_hit, float a_width, out uint a_details)
{
	a_details = 0;
	const RaySceneObject object = RayScene_Object(a_scene, a_hit.Object);
	if (!(object.Flags & kRaySceneObjectCutout))
		return false;
	const RaySceneTriangle triangle_ = RayScene_FetchTriangle(a_scene, object, a_hit.Range, a_hit.Primitive);
	const float2 size = RayScene_TextureSize(object);
	const float lod = RayScene_Lod(triangle_, a_hit.ToWorld, size, a_width);
	float least = 1.0f, most = -1.0f;
	[loop] for (int i = 0; i < 27; ++i)
	{
		const float mip = max(0.0f, lod + i / 9 - 1);
		const float2 texel = exp2(ceil(mip)) / size;
		const float margin = RayScene_AlphaMargin(object, triangle_, a_hit.Bary, mip, float2(i % 3 - 1, i / 3 % 3 - 1) * texel);
		least = min(least, margin);
		most = max(most, margin);
	}
	// For the log: the least margin and the mip.
	a_details = uint(saturate(least) * 255.0f) | (uint(clamp(lod * 16.0f, 0.0f, 255.0f)) << 8);
	return least < 0.0f && most >= 0.0f;
}

void FollowSurface(RaySceneFrame a_scene, float2 a_ndc, float a_depth, RayDesc a_ray, float a_spread, RWStructuredBuffer<uint> a_results)
{
	const bool inRange = a_depth < 1.0f && (Surface != kRaySceneSurfaceFirstPerson || a_depth <= DepthRange);
	const float raster = inRange ? dot(EyeRelative(a_ndc, a_depth), a_ray.Direction) : 1.0e30f;
	// Grass stands as planted, and the raster has it in the wind.
	const float tolerance = inRange ? 0.5f + 0.001f * raster + (Surface == kRaySceneSurfaceGrass ? kGrassBound : 0.0f) : 0.0f;
	if (inRange)
		InterlockedAdd(a_results[kSurfaceRaster], 1);
	RaySceneHit found;
	if (!RayScene_Trace(a_scene, a_ray, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, RayScene_MaskOf(Surface), a_spread, found) || found.T > raster + tolerance)
		return;
	InterlockedAdd(a_results[kSurfacePixels], 1);
	if (found.T >= raster - tolerance)
		InterlockedAdd(a_results[kSurfaceMatch], 1);
	const RaySceneObject object = RayScene_Object(a_scene, found.Object);
	const RaySceneTriangle triangle_ = RayScene_FetchTriangle(a_scene, object, found.Range, found.Primitive);
	const float3 local = triangle_.Position[0] * (1.0f - found.Bary.x - found.Bary.y) + triangle_.Position[1] * found.Bary.x + triangle_.Position[2] * found.Bary.y;
	float3 placed = mul(found.ToWorld, float4(local, 1.0f));
	// Grass has no object slot, so its instance is all there is.
	if (Surface != kRaySceneSurfaceGrass) {
		StructuredBuffer<DCLFPlacement> placements = ResourceDescriptorHeap[PlacementsIndex];
		const DCLFPlacement placement = placements[found.Object];
		[unroll] for (uint i = 0; i < 3; ++i)
			placed[i] = dot(placement.World[i].xyz, local) + (placement.World[i].w - a_scene.Anchor[i]);
	}
	if (RayScene_SurfaceKind(object) == Surface && length(placed - (a_ray.Origin + a_ray.Direction * found.T)) <= 0.1f + 1.0e-4f * found.T)
		InterlockedAdd(a_results[kSurfacePlaced], 1);
	const RaySceneSurface surface = RayScene_SurfaceAt(a_scene, a_ray, found, a_spread * found.T);
	if (dot(surface.Normal, surface.TriangleNormal) > 0.0f)
		InterlockedAdd(a_results[kSurfaceNormals], 1);
	InterlockedAdd(a_results[kSurfaceOpacity], uint(saturate(surface.Opacity) * 255.0f));
}

[numthreads(8, 8, 1)] void main(uint2 a_pixel : SV_DispatchThreadID) {
	RWStructuredBuffer<uint> results = ResourceDescriptorHeap[ResultsIndex];
	if (Begin) {
		const uint word = a_pixel.x / 8 * 64 + a_pixel.y * 8 + a_pixel.x % 8;
		if (word < kCounters + kSampleCount * kSampleWords)
			results[word] = word == kStamp ? Stamp : 0;
		const RaySceneFrame frame = RayScene_Load(FrameIndex);
		if (word == kActiveInstances)
			results[word] = frame.ActiveInstances;
		if (word == kMissingInstances)
			results[word] = frame.MissingInstances;
		if (word == kWaitingInstances)
			results[word] = frame.WaitingInstances;
		if (word == kMovingInstances)
			results[word] = frame.MovingInstances;
		StructuredBuffer<uint> frameWords = ResourceDescriptorHeap[FrameIndex];
		if (word == kSurfaceActive)
			results[word] = frameWords[16 + Surface];
		if (word == kTreeLodActive)
			results[word] = frameWords[13];
		if (word == kSurfaceMissing)
			results[word] = frameWords[24 + Surface];
		return;
	}
	if (any(a_pixel >= Size))
		return;
	Texture2D<float> depths = ResourceDescriptorHeap[DepthIndex];
	const RaySceneFrame scene = RayScene_Load(FrameIndex);
	const float depth = depths[a_pixel];
	const float2 ndc = NdcOf(a_pixel);
	// The raster clips at the near and the far plane.
	const float3 start = EyeRelative(ndc, 0.0f);
	const float3 direction = normalize(start);
	const float nearest = length(start), farthest = min(length(EyeRelative(ndc, DepthRange)), 1.0e6f);
	const float spread = length(EyeRelative(NdcOf(int2(a_pixel) + int2(1, 0)), 0.0f) - start) / nearest;
	InterlockedAdd(results[kPixels], 1);
	if (Surface != 0)
		FollowSurface(scene, ndc, depth, RayScene_Ray(Eye, direction, nearest, farthest), spread, results);
	if (Surface == kRaySceneSurfaceFirstPerson)
		return;
	RaySceneHit found;
	const bool hit = RayScene_Trace(scene, RayScene_Ray(Eye, direction, nearest, farthest), RAY_FLAG_CULL_BACK_FACING_TRIANGLES, spread, found);
	const float t = found.T;
	const bool sky = depth >= 1.0f;

	if (all((a_pixel & 7) == 4)) {
		InterlockedAdd(results[kTileRays], 1);
		if (hit)
			InterlockedAdd(results[kTileHits], 1);
	}
	if (sky && !hit) {
		InterlockedAdd(results[kSky], 1);
		return;
	}
	const uint flags = hit ? RayScene_Object(scene, found.Object).Flags : 0;
	if (sky && (flags & kRaySceneObjectLodLand)) {
		// Drawn a little behind itself (below), its farthest part is behind the far plane.
		const float nearPlane = length(EyeRelative(0.0f, 0.0f)), farPlane = length(EyeRelative(0.0f, DepthRange));
		if (t * dot(direction, normalize(EyeRelative(0.0f, 0.0f))) > farPlane * (1.0f - 0.5f / nearPlane)) {
			InterlockedAdd(results[kSky], 1);
			return;
		}
	}
	if ((flags >> kRaySceneObjectSurfaceShift) & 7)
		InterlockedAdd(results[kForeign], 1);
	float drawn = depth;
	if (flags & kRaySceneObjectLodLand) {
		// Far LOD land is drawn a little behind itself (LodLandscape.hlsli, AdjustLodLandscapeVertexPositionCS).
		const float ahead = t * dot(direction, normalize(EyeRelative(0.0f, 0.0f)));
		drawn -= min(1.0f, 1.0e-4f * max(0.0f, ahead - 70000.0f)) * 0.5f / ahead;
	}
	const float raster = sky ? 1.0e30f : dot(EyeRelative(ndc, drawn), direction);
	// What a step of a 24-bit depth is worth at this distance, and the transforms' rounding.
	const float kStep = 2.0f / 16777216.0f;
	const float tolerance = sky ? 0.0f : 0.5f + 0.001f * raster + abs(dot(EyeRelative(ndc, min(drawn + kStep, DepthRange)), direction) - dot(EyeRelative(ndc, max(drawn - kStep, 0.0f)), direction));
	const bool isNear = raster < NearDistance;
	if (isNear)
		InterlockedAdd(results[kNearPixels], 1);
	// A moving object behind what the raster drew, such as an actor, says nothing about where the raster has the object.
	if ((flags & kRaySceneObjectMoving) && t <= raster + tolerance)
		InterlockedAdd(results[kMovingPixels], 1);
	if ((flags & kRaySceneObjectLod) && t <= raster + tolerance)
		InterlockedAdd(results[kLodPixels], 1);
	const bool sways = (flags & kRaySceneObjectSways) != 0, land = (flags & kRaySceneObjectLodLand) != 0;
	const bool treeLod = (flags & kRaySceneObjectTreeLod) != 0;
	const bool skin = (flags & kRaySceneObjectDeformed) != 0 && !sways && !land;
	if (sways && t <= raster + tolerance && !((flags & kRaySceneObjectFading) && t < raster - tolerance))
		InterlockedAdd(results[kSwayPixels], 1);
	if (treeLod && t <= raster + tolerance)
		InterlockedAdd(results[kTreeLodPixels], 1);
	if (land && t <= raster + tolerance)
		InterlockedAdd(results[kLandPixels], 1);
	// One that fades in is blended over what the depth has, which says nothing about its pose.
	if (skin && t <= raster + tolerance && !((flags & kRaySceneObjectFading) && t < raster - tolerance))
		InterlockedAdd(results[kSkinPixels], 1);
	if (hit && !sky && abs(t - raster) <= tolerance) {
		InterlockedAdd(results[kMatch], 1);
		if (isNear)
			InterlockedAdd(results[kNearMatch], 1);
		if (flags & kRaySceneObjectCutout)
			InterlockedAdd(results[kCutoutMatch], 1);
		if (flags & kRaySceneObjectMoving)
			InterlockedAdd(results[kMovingMatch], 1);
		if (flags & kRaySceneObjectLod)
			InterlockedAdd(results[kLodMatch], 1);
		if (skin)
			InterlockedAdd(results[kSkinMatch], 1);
		if (sways)
			InterlockedAdd(results[kSwayMatch], 1);
		if (treeLod)
			InterlockedAdd(results[kTreeLodMatch], 1);
		if (land)
			InterlockedAdd(results[kLandMatch], 1);
		if (hit && RayScene_Object(scene, found.Object).Ranges)
			InterlockedAdd(results[kRangedMatch], 1);
		return;
	}
	if ((flags & kRaySceneObjectFading) && t < raster) {
		InterlockedAdd(results[kFadingPixels], 1);
		return;
	}
	if (!hit || t > raster) {
		// A cutout the ray went through, just where the raster has a surface?
		RaySceneHit passed;
		uint ignored;
		const bool cutout = RayScene_TraceOpaque(scene, RayScene_Ray(Eye, direction, max(raster - tolerance, nearest), raster + tolerance), RAY_FLAG_CULL_BACK_FACING_TRIANGLES,
								kRaySceneCutout, passed) &&
		                    AtHoleEdge(scene, passed, spread * raster, ignored);
		InterlockedAdd(results[cutout ? kAlphaEdge : kRasterOnly], 1);
		return;
	}
	[loop] for (int i = 0; i < 9; ++i)
	{
		const int2 offset = int2(i % 3 - 1, i / 3 - 1);
		const int2 neighbour = int2(a_pixel) + offset;
		// A read outside the texture gives 0, and the test leaves it out.
		const float other = depths[neighbour];
		if (any(offset != 0) && all(neighbour >= 0) && all(neighbour < int2(Size)) && other < 1.0f && abs(length(EyeRelative(NdcOf(neighbour), other)) - t) <= 1.0f + 0.02f * t) {
			InterlockedAdd(results[kEdge], 1);
			if (skin)
				InterlockedAdd(results[kSkinEdge], 1);
			if (sways)
				InterlockedAdd(results[kSwayEdge], 1);
			return;
		}
	}
	uint details;
	if (AtHoleEdge(scene, found, spread * t, details)) {
		InterlockedAdd(results[kAlphaEdge], 1);
		if (sways)
			InterlockedAdd(results[kSwayEdge], 1);
		return;
	}
	if (treeLod) {
		InterlockedAdd(results[kTreeLodFront], 1);
		return;
	}
	InterlockedAdd(results[kFront], 1);
	// A sample per object, not eight pixels of the same one.
	const uint base = kCounters + found.Object % kSampleCount * kSampleWords;
	uint held;
	InterlockedCompareExchange(results[base + 1], 0, found.Object + 1, held);
	if (held == 0) {
		InterlockedAdd(results[kSamples], 1);
		results[base] = a_pixel.x | (a_pixel.y << 16);
		results[base + 2] = asuint(t);
		results[base + 3] = asuint(sky ? -1.0f : raster);
		results[base + 4] = details;
	}
}
