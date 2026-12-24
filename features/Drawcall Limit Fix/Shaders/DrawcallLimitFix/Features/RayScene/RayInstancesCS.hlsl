// Drawcall Limit Fix. The ray scene's instances: one per object slot, from the rows this frame's depth pass draws with (RayPasses.cpp),
// and the object's row for the shaders that trace (Common/RayScene.hlsli).
//
// Instance i is object slot i, and names it. A slot the ray scene does not hold, whose structure is not built yet, or that is hidden, gets no bottom
// level structure, which makes it inactive. So does one that faded out, and a cutout whose texture is not loaded, which the depth pass does not draw either.
//
// Fades follow the depth pass's cull (BuildDrawsCS.hlsl, StampFrustum). For a fade root that was in view last frame, FadeStateCS decided
// whether it is drawn. Out of view nothing steps the root, so the object's distance decides. A ray has no partial cover: an object that is
// fading is there whole.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

#include "Common/DCLFPlacement.hlsli"
#include "Common/DeviceRef.hlsli"
#include "Common/LinearDispatch.hlsli"
#include "Common/RayScene.hlsli"

// Must match InstanceConstants in RayPasses.cpp.
cbuffer InstanceConstants : register(b0)
{
	uint RowsIndex;        // StructuredBuffer<Row>, by object slot
	uint AddressesIndex;   // StructuredBuffer<uint2>, by geometry
	uint PlacementsIndex;  // StructuredBuffer<DCLFPlacement>, by object slot
	uint InstancesIndex;   // RWStructuredBuffer<Instance>
	float3 Anchor;
	uint FrameIndex;  // RWStructuredBuffer<uint>: FrameRow in RayStructures.h
	float3 InstanceAnchor;
	uint ObjectCount;
	uint StampOrSeeds;     // Begin: the run's stamp. Otherwise StructuredBuffer<FadeRootStatic>, two per root, or 0
	uint Begin;            // 1: write the frame row, 0: write the instances
	uint MeshesIndex;      // StructuredBuffer<Mesh>, by geometry
	uint ObjectsOutIndex;  // RWStructuredBuffer<RaySceneObject>, by object slot
	uint2 MaterialRows;    // refs: the installed material rows, and the frame's copy of the animated ones
	uint2 AnimatedRows;
	uint AnimatedCount;
	uint TlasOrShading;    // Begin: the structure's descriptor, for the frame row. Otherwise StructuredBuffer<ShadingRow>, by object slot
	uint ObjectsIndex;     // likewise: the objects' SRV
	uint TestFlags;        // kTest*
	uint FadeRootsIndex;   // StructuredBuffer<FadeRootStatic>, or 0
	uint FadeStatesIndex;  // StructuredBuffer<FadeNodeState>, by root: as the last frame left them. Or 0.
	uint RangesIndex;      // for the frame row
	uint PartsIndex;       // likewise
	float4 FadeEye;        // the camera fades are measured from, and its LOD factor. 0: none was seen yet.
}

// Must match SlotRow in RayRegistry.h.
struct Row
{
	uint Geometry;       // its geometry's index plus one, or 0, and flags
	uint Material;       // the material slot, a flag, and the alpha threshold in the top byte
	uint FadeRoot;       // ~0: none
	float FadeDistance;  // 0: none. Positive ones scale with the LOD factor, negative ones do not.
	uint Swaying;        // the geometry's index plus one of a rigid tree's own mesh, or 0
	uint Shading;        // RaySceneObject::Shading
};

// Must match FadeNodeState and FadeRootStatic in Records.h.
struct FadeNodeState
{
	uint Flags;
	float CurrentFade;
	float SnapRadius;
	int LastVisible;
	float AmountFade;
	float Metric;
	float PreviousMetric;
	float Blend;
	uint Levels;
	uint Generation;
	uint Verdict;
	uint Frame;
};
struct FadeRootStatic
{
	FadeNodeState Initial;
	float Radius;
	float FadeAmount;
	float NearDistance;
	float FarDistance;
	uint Object;
	uint Bits;
	float LodScale;
	uint Generation;
};
static const uint kFadeVerdictServiced = 1u << 2;
static const uint kFadeVerdictDrawn = 1u << 3;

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
	uint Ranges;
	uint2 Padding;
};

// Must match BindlessShading in LightingConstants.h.
struct ShadingRow
{
	float4 MaterialData;  // the material's alpha in z
	float4 EmitColor;
	float4 Rest[6];
};

static const uint kGeometryMask = 0x000FFFFF;
static const uint kSurfaceShift = 20;
static const uint kEffect = 1u << 23;
static const uint kSeeThrough = 1u << 24;
static const uint kAdds = 1u << 25;
static const uint kLodLand = 1u << 26;
static const uint kSways = 1u << 27;
static const uint kObjectLod = 1u << 28;
static const uint kFading = 1u << 29;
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
static const uint kSurfacesActiveWord = 16;
static const uint kSurfacesMissingWord = 24;

static const uint kTestSkipAlpha = 1u << 0;   // cutouts are solid
static const uint kTestLateMovers = 1u << 1;  // moving objects are where they were a frame ago
static const uint kTestSkipFades = 1u << 2;   // objects that faded out stay
static const uint kTestSolidSurfaces = 1u << 3;  // every kind of surface has the solid ones' mask too

static const uint kMaterialRowBytes = 1024;
static const uint kMaterialRowTexcoord = 32;
static const uint kMaterialRowHeader = 768;
static const uint kMaterialRowTextures = kMaterialRowHeader + 16;
static const uint kMaterialRowSamplers = kMaterialRowHeader + 80;

// A root's state, or the seed that decides its first frame in view (BuildDrawsCS.hlsl, RootState).
FadeNodeState RootState(uint a_root, FadeRootStatic a_row)
{
	StructuredBuffer<FadeNodeState> states = ResourceDescriptorHeap[FadeStatesIndex];
	const FadeNodeState state = states[a_root];
	if (state.Generation == a_row.Generation)
		return state;
	if (StampOrSeeds != 0) {
		StructuredBuffer<FadeRootStatic> seeds = ResourceDescriptorHeap[StampOrSeeds];
		uint count, stride;
		seeds.GetDimensions(count, stride);
		const uint at = 2u * a_root + ((a_row.Bits & (1u << 23)) != 0u ? 1u : 0u);
		if (at < count && seeds[at].Generation == a_row.Generation)
			return seeds[at].Initial;
	}
	return a_row.Initial;
}

// Whether an object faded out. Mirrors BuildDrawsCS.hlsl's RootDecides, but for one case: a root that was never in view and is at fade 0
// stays, because it would fade in only when the camera sees it, and a ray may see it before. a_fading: it is drawn in part, so the depth pass leaves it to the forward pass.
bool FadedOut(Row a_row, float3 a_fadeNode, out bool a_fading)
{
	a_fading = (a_row.Geometry & kFading) != 0;
	if (a_row.FadeRoot != 0xFFFFFFFFu && FadeRootsIndex != 0 && FadeStatesIndex != 0) {
		StructuredBuffer<FadeRootStatic> roots = ResourceDescriptorHeap[FadeRootsIndex];
		const FadeRootStatic root = roots[a_row.FadeRoot];
		if (root.Generation != 0) {
			const FadeNodeState state = RootState(a_row.FadeRoot, root);
			if (state.Verdict & kFadeVerdictServiced) {
				a_fading = a_fading || state.CurrentFade < 1.0f;
				return (state.Verdict & kFadeVerdictDrawn) == 0;
			}
			// The engine hides a root this way, whatever its distance: object LOD that loaded cells cover, and references that wait for their
			// LOD to go. A root of another class, or of LOD type 6, ignores it.
			if (root.FadeAmount == 0.0f && (root.Bits & 3u) != 3u && ((state.Levels >> 8) & 0xFu) != 6u)
				return true;
		}
	}
	const float limit = abs(a_row.FadeDistance);
	return min(limit, FadeEye.w) > 0.0f && length(a_fadeNode - FadeEye.xyz) * (a_row.FadeDistance > 0.0f ? FadeEye.w : 1.0f) > limit;
}

[numthreads(64, 1, 1)] void main(uint3 a_thread : SV_DispatchThreadID) {
	const uint a_slot = LinearThread(a_thread.xy, 64);
	RWStructuredBuffer<uint> frame = ResourceDescriptorHeap[FrameIndex];
	if (Begin) {
		// One thread writes the whole row, each word once: nothing orders two threads' writes of one word.
		if (a_slot == 0) {
			[unroll] for (uint word = 5; word < 32; ++word) {
				if (word != 8 && word != 9 && word != 11 && word != 12)
					frame[word] = 0;
			}
			frame[0] = asuint(Anchor.x);
			frame[1] = asuint(Anchor.y);
			frame[2] = asuint(Anchor.z);
			frame[3] = ObjectCount;
			frame[4] = StampOrSeeds;
			frame[8] = TlasOrShading;
			frame[9] = ObjectsIndex;
			frame[11] = RangesIndex;
			frame[12] = PartsIndex;
		}
		return;
	}
	if (a_slot >= ObjectCount)
		return;
	StructuredBuffer<Row> rows = ResourceDescriptorHeap[RowsIndex];
	RWStructuredBuffer<Instance> instances = ResourceDescriptorHeap[InstancesIndex];
	RWStructuredBuffer<RaySceneObject> objects = ResourceDescriptorHeap[ObjectsOutIndex];
	Instance instance = (Instance)0;
	const Row row = rows[a_slot];
	if (row.Geometry & kGeometryMask) {
		StructuredBuffer<uint2> addresses = ResourceDescriptorHeap[AddressesIndex];
		StructuredBuffer<DCLFPlacement> placements = ResourceDescriptorHeap[PlacementsIndex];
		StructuredBuffer<Mesh> meshes = ResourceDescriptorHeap[MeshesIndex];
		uint geometry = (row.Geometry & kGeometryMask) - 1;
		uint2 structure = addresses[geometry];
		// While the wind reaches a tree, it has a mesh of its own.
		if (row.Swaying && any(addresses[row.Swaying - 1])) {
			geometry = row.Swaying - 1;
			structure = addresses[geometry];
		}
		const DCLFPlacement placement = placements[a_slot];
		bool fading;
		const bool fadedOut = FadedOut(row, placement.LodFadeNode.xyz, fading);
		fading = fading && !fadedOut;
		// In first person the frame hides the player's body from every view (kHiddenBoundRadius), also from what decides fades.
		const bool hidden = placement.Bound.w < 0.0f;
		const bool shown = hidden || !fadedOut || (TestFlags & kTestSkipFades);
		const bool cutout = (row.Geometry & kCutout) != 0, seeThrough = (row.Geometry & kSeeThrough) != 0;
		const uint kind = (row.Geometry >> kSurfaceShift) & 7, surface = hidden ? kRaySceneSurfaceShadowOnly : kind;

		const Mesh mesh = meshes[geometry];
		RaySceneObject object;
		object.Vertices = mesh.Vertices;
		object.Indices = mesh.Indices;
		object.Layout = mesh.Layout;
		object.Geometry = geometry;
		object.Material = row.Material & kMaterialSlotMask;
		object.AlphaRef = (row.Material >> 24) / 255.0f;
		object.Ranges = mesh.Ranges;
		// A row a frame patch writes is read from the frame's copy, as the draws do (DCLFObjects.hlsli, DCLFSequenceRows).
		object.Texcoord = float4(0.0f, 0.0f, 1.0f, 1.0f);
		object.Texture = object.Sampler = object.Normal = object.NormalSampler = 0;
		object.Shading = row.Shading;
		object.MaterialRow = object.Emit = 0;
		object.Opacity = 1.0f;
		// A shadow caster has no material. The player's hidden body has.
		if (kind != kRaySceneSurfaceShadowOnly) {
			DeviceRef material = DeviceRefAdd(MaterialRows, object.Material * kMaterialRowBytes);
			const uint animated = DeviceLoadUniform(uint, DeviceRefAdd(material, kMaterialRowHeader));
			if (animated < AnimatedCount)
				material = DeviceRefAdd(AnimatedRows, animated * kMaterialRowBytes);
			object.MaterialRow = material;
			object.Texture = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowTextures));
			object.Sampler = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowSamplers));
			// PerMaterial of Lighting.hlsl and of Effect.hlsl.
			if (kind != kRaySceneSurfaceWater)
				object.Texcoord = asfloat(DeviceLoad(uint4, DeviceRefAdd(material, (row.Geometry & kEffect) ? 0 : kMaterialRowTexcoord)));
			if (!(row.Geometry & kEffect) && kind != kRaySceneSurfaceWater) {
				object.Normal = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowTextures + 4));
				object.NormalSampler = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowSamplers + 4));
			}
			if (seeThrough || (row.Geometry & kEffect)) {
				StructuredBuffer<ShadingRow> shading = ResourceDescriptorHeap[TlasOrShading];
				const ShadingRow shaded = shading[a_slot];
				if (seeThrough)
					object.Opacity = saturate(shaded.MaterialData.z);
				if (row.Geometry & kEffect) {
					const uint4 halves = f32tof16(float4(shaded.EmitColor.xyz, shaded.MaterialData.z));
					object.Emit = halves.xz | (halves.yw << 16);
				}
			}
		}
		bool moving = false;
		[unroll] for (uint r = 0; r < 3; ++r)
			moving = moving || any(placement.World[r] != placement.PreviousWorld[r]);
		object.Flags = (cutout ? kRaySceneObjectCutout : 0) | ((row.Material & kVertexAlpha) ? kRaySceneObjectVertexAlpha : 0) | (moving ? kRaySceneObjectMoving : 0) |
		               (fading ? kRaySceneObjectFading : 0) | ((row.Geometry & kObjectLod) ? kRaySceneObjectLod : 0) |
		               ((mesh.Layout & kRaySceneLayoutDeformed) ? kRaySceneObjectDeformed : 0) | ((row.Geometry & kSways) ? kRaySceneObjectSways : 0) |
		               ((row.Geometry & kLodLand) ? kRaySceneObjectLodLand : 0) | (seeThrough ? kRaySceneObjectSeeThrough : 0) |
		               ((row.Geometry & kAdds) ? kRaySceneObjectAdds : 0) | (surface << kRaySceneObjectSurfaceShift);
		objects[a_slot] = object;

		const bool waiting = cutout && object.Texture == 0;
		if (shown && waiting)
			InterlockedAdd(frame[kWaitingInstancesWord], 1);
		if (shown && !waiting && !any(structure)) {
			InterlockedAdd(frame[kMissingInstancesWord], 1);
			InterlockedAdd(frame[kSurfacesMissingWord + surface], 1);
		}
		if (shown && !waiting && any(structure)) {
			const bool late = moving && (TestFlags & kTestLateMovers);
			float4 world[3];
			[unroll] for (uint i = 0; i < 3; ++i)
			{
				world[i] = late ? placement.PreviousWorld[i] : placement.World[i];
				instance.Transform[i] = float4(world[i].xyz, world[i].w - InstanceAnchor[i]);
			}
			// Rays tell front from back in the mesh's own space, the rasterizer on the screen: a mirrored object differs.
			const bool mirrored = dot(world[0].xyz, cross(world[1].xyz, world[2].xyz)) < 0.0f;
			uint flags = ((row.Geometry & kTwoSided) ? kInstanceCullDisable : 0) | (mirrored ? kInstanceFrontCounterClockwise : 0);
			// Structures are built opaque, because objects with and without holes share a mesh's.
			if ((cutout || (seeThrough && object.Texture != 0)) && !(TestFlags & kTestSkipAlpha))
				flags |= kInstanceForceNonOpaque;
			uint mask = surface != kRaySceneSurfaceSolid ? RayScene_MaskOf(surface) : cutout ? kRaySceneCutout : kRaySceneOpaque;
			if (TestFlags & kTestSolidSurfaces)
				mask |= kRaySceneOpaque;
			instance.IdAndMask = a_slot | (mask << 24);
			instance.ContributionAndFlags = flags << 24;
			instance.Structure = structure;
			InterlockedAdd(frame[kActiveInstancesWord], 1);
			InterlockedAdd(frame[kSurfacesActiveWord + surface], 1);
			if (moving)
				InterlockedAdd(frame[kMovingInstancesWord], 1);
		}
	}
	instances[a_slot] = instance;
}
