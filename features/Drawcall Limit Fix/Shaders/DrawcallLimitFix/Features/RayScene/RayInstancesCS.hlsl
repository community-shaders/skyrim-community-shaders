// The ray scene's instances, one per object slot, from the rows this frame's depth pass draws with (RayPasses.cpp), and the object's row for
// the shaders that trace (Common/RayScene.hlsli).
// A slot gets no bottom level structure, which makes it inactive, when the ray scene does not hold it, its structure is not built yet, it
// is hidden or faded out, or it is a cutout whose texture is not loaded, which the depth pass does not draw either.
// Fades follow the depth pass's cull (BuildDrawsCS.hlsl, StampFrustum): FadeStateCS decides for a fade root that was in view last frame,
// else the object's distance does. A ray has no partial cover, so a fading object is there whole.
//

#include "Common/DCLFPlacement.hlsli"
#include "Common/DeviceRef.hlsli"
#include "Common/LinearDispatch.hlsli"
#include "Common/RayScene.hlsli"
#include "DrawcallLimitFix/Features/RayScene/RayInstance.hlsli"
#include "SceneRenderer/FadeRoots.hlsli"

// Must match InstanceConstants in RayPasses.cpp.
cbuffer InstanceConstants : register(b0)
{
	uint RowsIndex;        // StructuredBuffer<Row>, by object slot
	uint AddressesIndex;   // StructuredBuffer<uint2>, by geometry
	uint PlacementsIndex;  // StructuredBuffer<DCLFPlacement>, by object slot
	uint InstancesIndex;   // RWStructuredBuffer<Instance>
	float3 Anchor;
	uint FrameIndex;  // RWStructuredBuffer<uint>: FrameRow in RayStructures.h
	uint ObjectCount;
	uint StampOrSeeds;         // Begin: the run's stamp. Otherwise StructuredBuffer<FadeRootStatic>, two per root, or 0
	uint Begin;                // 1: write the frame row, 0: write the instances
	uint MeshesIndex;          // StructuredBuffer<Mesh>, by geometry
	uint2 MaterialRows;        // the installed material rows' ref
	uint MaterialFramesIndex;  // StructuredBuffer<MaterialFrameRow>, by material slot
	uint ObjectsOutIndex;      // RWStructuredBuffer<RaySceneObject>, by object slot
	uint TlasOrShading;        // Begin: the structure's descriptor, for the frame row. Otherwise StructuredBuffer<ShadingRow>, by object slot
	uint ObjectsIndex;         // likewise: the objects' SRV
	uint MapHides;             // the world map hides the world, so no object of it is in the structure
	uint FadeRootsIndex;       // StructuredBuffer<FadeRootStatic>, or 0
	uint FadeStatesIndex;      // StructuredBuffer<FadeNodeState>, by root: as the last frame left them. Or 0.
	uint RangesIndex;          // for the frame row
	uint PartsIndex;           // likewise
	uint Padding;
	float4 FadeEye;  // the camera fades are measured from, and its LOD factor. 0: none was seen yet.
}

// Must match SlotRow in RayRegistry.h.
struct Row
{
	uint Geometry;       // its geometry's index plus one, or 0, and flags
	uint Material;       // the material slot, a flag, and the alpha threshold in the top byte
	uint FadeRoot;       // ~0: none
	float FadeDistance;  // 0: none. Positive ones scale with the LOD factor, negative ones do not.
	uint Swaying;        // the geometry's index plus one of a rigid tree's own mesh, or 0
};

// Must match DCLFMaterialFrameRow in Common/DCLFObjects.hlsli.
struct MaterialFrameRow
{
	float4 TexcoordOffset;
	float4 Variables[3];
};

// Must match BindlessShading in LightingConstants.h.
struct ShadingRow
{
	float4 MaterialData;  // the material's alpha in z
	float4 Rest[7];
};

static const uint kGeometryMask = 0x000FFFFF;      // Mirrors kRowGeometryMask
static const uint kSurfaceShift = 20;              // Mirrors kRowSurfaceShift
static const uint kEffect = 1u << 23;              // Mirrors kRowEffect
static const uint kSeeThrough = 1u << 24;          // Mirrors kRowSeeThrough
static const uint kAdds = 1u << 25;                // Mirrors kRowAdds
static const uint kLodLand = 1u << 26;             // Mirrors kRowLodLand
static const uint kSways = 1u << 27;               // Mirrors kRowSways
static const uint kObjectLod = 1u << 28;           // Mirrors kRowObjectLod
static const uint kFading = 1u << 29;              // Mirrors kRowFading
static const uint kCutout = 1u << 30;              // Mirrors kRowCutout
static const uint kTwoSided = 1u << 31;            // Mirrors kRowTwoSided
static const uint kVertexAlpha = 1u << 23;         // Mirrors kMaterialVertexAlpha
static const uint kMaterialMapHidden = 1u << 22;   // Mirrors kMaterialMapHidden
static const uint kMaterialSlotMask = 0x003FFFFF;  // Mirrors kMaterialSlotMask

static const uint kMaterialRowBytes = 1024;                        // Mirrors kMaterialRowBytes
static const uint kMaterialRowHeader = 768;                        // Mirrors kMaterialRowHeader
static const uint kMaterialRowTextures = kMaterialRowHeader + 16;  // Mirrors kMaterialRowHeader + offsetof(MaterialRowHeader, textures)
static const uint kMaterialRowSamplers = kMaterialRowHeader + 80;  // Mirrors kMaterialRowHeader + offsetof(MaterialRowHeader, samplers)

// A root's state, or the seed that decides its first frame in view, as BuildDrawsCS.hlsl's RootState. But a root that no update has reached
// keeps its row's fade, since a ray may see it before the camera does.
FadeNodeState RootState(uint a_root, FadeRootStatic a_row)
{
	StructuredBuffer<FadeNodeState> states = ResourceDescriptorHeap[FadeStatesIndex];
	const FadeNodeState state = states[a_root];
	if (state.Generation == a_row.Generation)
		return state;
	if (StampOrSeeds != 0) {
		StructuredBuffer<FadeRootStatic> seeds = ResourceDescriptorHeap[StampOrSeeds];
		FadeRootStatic seed;
		if (FadeSeedOf(seeds, a_root, a_row, seed))
			return seed.Initial;
	}
	return a_row.Initial;
}

// Mirrors BuildDrawsCS.hlsl's RootDecides, but a root that was never in view and is at fade 0 stays: a ray may see it before the camera
// does. a_fading: it is drawn in part, so the depth pass leaves it to the forward pass.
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
			// The engine hides a root this way at any distance: object LOD that loaded cells cover, and references that wait for their LOD to go. A
			// root of another class, or of LOD type 6, ignores it.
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
		// One thread writes the whole row, since nothing orders two threads' writes of one word.
		if (a_slot == 0) {
			[unroll] for (uint word = 5; word < 32; ++word)
			{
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
			// The structure has at least one instance, which nothing below writes without objects, and it may name an ended world's.
			if (ObjectCount == 0) {
				RWStructuredBuffer<Instance> first = ResourceDescriptorHeap[InstancesIndex];
				first[0] = (Instance)0;
			}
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
		// While the wind reaches a tree, it draws a mesh of its own.
		if (row.Swaying && any(addresses[row.Swaying - 1])) {
			geometry = row.Swaying - 1;
			structure = addresses[geometry];
		}
		const DCLFPlacement placement = placements[a_slot];
		bool fading;
		const bool fadedOut = FadedOut(row, placement.LodFadeNode.xyz, fading);
		fading = fading && !fadedOut;
		// In first person the frame hides the player's body from every view (kHiddenBoundRadius).
		const bool hidden = placement.Bound.w < 0.0f;
		const bool mapHidden = (row.Material & kMaterialMapHidden) && MapHides;
		bool shown = !mapHidden && (hidden || !fadedOut);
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
		object.Texcoord = float4(0.0f, 0.0f, 1.0f, 1.0f);
		object.Texture = object.Sampler = object.Normal = object.NormalSampler = object.Padding = 0;
		object.Opacity = 1.0f;
		// A shadow caster has no material. The player's hidden body has.
		if (kind != kRaySceneSurfaceShadowOnly) {
			const DeviceRef material = DeviceRefAdd(MaterialRows, object.Material * kMaterialRowBytes);
			object.Texture = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowTextures));
			object.Sampler = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowSamplers));
			if (kind != kRaySceneSurfaceWater) {
				StructuredBuffer<MaterialFrameRow> frames = ResourceDescriptorHeap[MaterialFramesIndex];
				object.Texcoord = frames[object.Material].TexcoordOffset;
			}
			if (!(row.Geometry & kEffect) && kind != kRaySceneSurfaceWater) {
				object.Normal = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowTextures + 4));
				object.NormalSampler = DeviceLoad(uint, DeviceRefAdd(material, kMaterialRowSamplers + 4));
			}
			if (seeThrough) {
				StructuredBuffer<ShadingRow> shading = ResourceDescriptorHeap[TlasOrShading];
				object.Opacity = saturate(shading[a_slot].MaterialData.z);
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

		// The engine draws meshes with a material alpha of 0, such as hidden parts of an outfit. An effect's palette can still give that alpha a
		// colour, so what traces decides on effects by their opacity.
		if (seeThrough && !(row.Geometry & kEffect) && object.Opacity == 0.0f)
			shown = false;
		const bool waiting = cutout && object.Texture == 0;
		if (shown && waiting)
			InterlockedAdd(frame[kWaitingInstancesWord], 1);
		if (shown && !waiting && !any(structure)) {
			InterlockedAdd(frame[kMissingInstancesWord], 1);
			InterlockedAdd(frame[kSurfacesMissingWord + surface], 1);
		}
		if (shown && !waiting && any(structure)) {
			[unroll] for (uint i = 0; i < 3; ++i)
				instance.Transform[i] = float4(placement.World[i].xyz, placement.World[i].w - Anchor[i]);
			// Rays tell front from back in the mesh's own space, the rasterizer on the screen, so a mirrored object differs.
			const bool mirrored = dot(placement.World[0].xyz, cross(placement.World[1].xyz, placement.World[2].xyz)) < 0.0f;
			uint flags = ((row.Geometry & kTwoSided) ? kInstanceCullDisable : 0) | (mirrored ? kInstanceFrontCounterClockwise : 0);
			// Structures are built opaque, because objects with and without holes share them.
			if (cutout || (seeThrough && object.Texture != 0))
				flags |= kInstanceForceNonOpaque;
			const uint mask = surface != kRaySceneSurfaceSolid ? RayScene_MaskOf(surface) : cutout ? kRaySceneCutout :
			                                                                                         kRaySceneOpaque;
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
