#ifndef __RAY_SCENE_DEPENDENCY_HLSL__
#define __RAY_SCENE_DEPENDENCY_HLSL__

// Tracing the ray scene: the acceleration structure of the world Drawcall Limit Fix draws (docs/development/ray-scene.md).
//
// A pass declares one buffer, "RayScene::Frame", and runs only in a frame that has a ray scene (DrawcallLimitFix::GetRayScene).
// Everything else is reached through that buffer:
//
//   const RaySceneFrame scene = RayScene_Load(frameIndex);
//   RaySceneHit hit;
//   if (RayScene_Trace(scene, RayScene_Ray(RayScene_ToAnchor(scene, worldPosition), direction, 0.0f, 1.0e6f), RAY_FLAG_NONE, spread, hit))
//       ...
//
// Rays are relative to the frame's anchor, in world units. An instance is an object slot.
//
// Cutouts (alpha-tested surfaces) are not opaque to a ray: RayScene_Trace and RayScene_Occluded look up each candidate's alpha.
// The mip follows from the ray's width at the hit (RayScene_Lod), and the sampler keeps it within the mips the texture has loaded.
// A ray never asks texture streaming for more: a surface only rays see keeps the mips it has.
//
// A ray finds solid surfaces, with or without holes, unless it asks for others by their mask: blended surfaces, effects, water, what only
// shadow maps draw, and the first person's arms. A blended surface or an effect is hit where its opacity is above nothing, and
// RayScene_SurfaceAt gives the opacity there. To see through it, trace on from the hit. RaySceneObject::Flags says which kind an object is.
//
// Only the native path has ray queries, so this file builds with DXC alone.

#if defined(CS_ORG_BINDLESS)

#	include "Common/DeviceRef.hlsli"

// Instance masks.
static const uint kRaySceneOpaque = 0x01;
static const uint kRaySceneCutout = 0x02;
static const uint kRaySceneAll = kRaySceneOpaque | kRaySceneCutout;  // of the solid surfaces
static const uint kRaySceneEffects = 0x04;
static const uint kRaySceneBlended = 0x08;
static const uint kRaySceneWater = 0x10;
static const uint kRaySceneShadowOnly = 0x20;   // the player's body in first person
static const uint kRaySceneFirstPerson = 0x40;  // placed for the first-person camera, whose field of view is another
static const uint kRaySceneGrass = 0x80;        // around the eye, as planted: the wind does not move it here. Only with CS_DCLF_RAY_SCENE_GRASS.

// The kinds of surface: Surface in RayEligibility.h.
static const uint kRaySceneSurfaceSolid = 0;
static const uint kRaySceneSurfaceBlended = 1;
static const uint kRaySceneSurfaceEffect = 2;
static const uint kRaySceneSurfaceWater = 3;
static const uint kRaySceneSurfaceShadowOnly = 4;
static const uint kRaySceneSurfaceFirstPerson = 5;
static const uint kRaySceneSurfaceGrass = 6;

// RaySceneObject::Geometry of grass and of tree LOD: this, and the mesh's slot.
static const uint kRaySceneGrassGeometry = 0x100000, kRaySceneTreeLodGeometry = 0x200000;

// The instance mask that finds a kind of surface.
uint RayScene_MaskOf(uint a_surface)
{
	switch (a_surface) {
	case kRaySceneSurfaceBlended:
		return kRaySceneBlended;
	case kRaySceneSurfaceEffect:
		return kRaySceneEffects;
	case kRaySceneSurfaceWater:
		return kRaySceneWater;
	case kRaySceneSurfaceShadowOnly:
		return kRaySceneShadowOnly;
	case kRaySceneSurfaceFirstPerson:
		return kRaySceneFirstPerson;
	case kRaySceneSurfaceGrass:
		return kRaySceneGrass;
	default:
		return kRaySceneAll;
	}
}

// The first words of RayScene::Frame. Must match FrameRow in RayStructures.h.
struct RaySceneFrame
{
	float3 Anchor;  // the world position rays are relative to
	uint ObjectCount;
	uint Stamp;  // counts the frames with a ray scene
	uint ActiveInstances;
	uint MissingInstances;  // shown, but without a structure yet
	uint WaitingInstances;  // cutouts whose texture is not loaded, so they are not in the scene
	uint Tlas;              // descriptor heap index
	uint Objects;           // StructuredBuffer<RaySceneObject>, by object slot
	uint MovingInstances;   // placed elsewhere than a frame ago
	uint Ranges;            // StructuredBuffer<uint>: the first index of each range of a mesh that has several
	uint Parts;             // StructuredBuffer<RayScenePart>: the partitions of the deformed objects
};

// An object slot's row. Must match ObjectRow in RayStructures.h.
struct RaySceneObject
{
	uint2 Vertices, Indices;  // refs (Common/DeviceRef.hlsli). The indices are 16-bit, from the object's first,
							  // or from the index buffer's start with several ranges.
	uint Layout;              // bytes: the vertex stride, the texture coordinates' offset, the colour's offset. 0xFF: it has none.
							  // Bits 25-29: the normal's offset in 32-bit words, or 0.
							  // With kRaySceneLayoutDeformed the refs and the bytes are in the object's parts instead.
	uint Flags;               // kRaySceneObject*
	uint Texture, Sampler;    // of the colour texture, in the descriptor heaps
	float4 Texcoord;          // offset, scale
	float AlphaRef;
	uint Geometry;  // objects with the same number share a mesh
	uint Material;  // DCLF's material slot
	uint Ranges;    // where the frame's Ranges have this object's, plus one. 0: its triangles are one range.
					// Of a deformed object, where the frame's Parts have its partitions, plus one.
	float Opacity;                // of the material. 1 for a surface that is not blended
	uint Normal, NormalSampler;  // of the normal map, or 0: effects, water and shadow casters have none here
	uint Shading;                // kRaySceneShading*: how the surface's colour comes about. 0 for grass and tree LOD
	uint2 MaterialRow;           // ref: DCLF's material row as this frame's draws read it, or null for shadow casters, grass and tree LOD
	uint2 Emit;                  // four halves: the colour of the property's emittance and the property's alpha. Effects alone have it.
};
// In RaySceneObject::Shading. Must match kShading* in RayRegistry.h.
static const uint kRaySceneShadingLandWeights = 0xFF;            // a landscape's layer weights in its vertices: two unorm4 from this byte on. 0: it is none.
static const uint kRaySceneShadingVertexColour = 1u << 8;        // the texture's colour is multiplied by the vertices'
static const uint kRaySceneShadingSnow = 1u << 9;                // projected snow covers what faces up
static const uint kRaySceneShadingPaletteColour = 1u << 10;      // an effect's palette gives its colour
static const uint kRaySceneShadingPaletteAlpha = 1u << 11;       // and its alpha
static const uint kRaySceneShadingIgnoreTextureAlpha = 1u << 12;  // an effect's texture has colour alone
static const uint kRaySceneShadingFalloff = 1u << 13;            // an effect fades with the angle it is seen from
static const uint kRaySceneShadingGlows = 1u << 14;              // an effect that adds light of its own, and takes none of the scene's
static const uint kRaySceneShadingTexture = 1u << 15;            // an effect has a texture
static const uint kRaySceneLayoutDeformed = 1u << 24;

// A partition of a deformed object. Must match PartRow in RayRegistry.h.
struct RayScenePart
{
	uint2 Vertices, Indices;  // the source vertices, and the partition's first index
	uint2 Positions;          // float3 per vertex: this frame's, in the space of the object's instance
	uint Layout;              // as RaySceneObject's
	uint Padding;
};
static const uint kRaySceneObjectCutout = 1u << 0;
static const uint kRaySceneObjectVertexAlpha = 1u << 1;
static const uint kRaySceneObjectMoving = 1u << 2;
static const uint kRaySceneObjectFading = 1u << 3;    // the raster draws it blended while it fades. A ray sees it whole.
static const uint kRaySceneObjectLod = 1u << 4;       // a shape of the object LOD, which stands in for cells that are not loaded
static const uint kRaySceneObjectDeformed = 1u << 5;  // its positions are its own: a skin, a face, a tree in the wind, or LOD land
static const uint kRaySceneObjectSways = 1u << 6;     // a tree or a plant
static const uint kRaySceneObjectLodLand = 1u << 7;   // the ground of cells that are not loaded
static const uint kRaySceneObjectSurfaceShift = 8;      // 3 bits: kRaySceneSurface*
static const uint kRaySceneObjectSeeThrough = 1u << 11;  // blended over what is behind it
static const uint kRaySceneObjectAdds = 1u << 12;        // blended, and it only adds light
static const uint kRaySceneObjectTreeLod = 1u << 13;     // crossed planes of the tree LOD, for the trees of cells that are not loaded. No wind moves them here.
uint RayScene_SurfaceKind(RaySceneObject a_object) { return (a_object.Flags >> kRaySceneObjectSurfaceShift) & 7; }

struct RaySceneHit
{
	uint Object;     // slot. Of grass and tree LOD, a row that many share, past the object slots (RaySceneFrame::ObjectCount).
	uint Range;      // of the object's index ranges
	uint Primitive;  // triangle of that range
	float2 Bary;     // weights of the triangle's second and third vertex
	float T;
	bool FrontFace;
	float3x4 ToWorld;  // from the mesh's space to the rays'
};

struct RaySceneTriangle
{
	float3 Position[3];  // in the mesh's space
	float2 Uv[3];        // as the colour texture is sampled
	float Alpha[3];      // of the vertices, 1 where the material does not use it
	float3 Normal[3];    // in the mesh's space. 0 where the mesh has none, and for a skin, whose bones turn them
};

RaySceneFrame RayScene_Load(uint a_frameIndex)
{
	StructuredBuffer<uint> words = ResourceDescriptorHeap[a_frameIndex];
	RaySceneFrame frame;
	frame.Anchor = asfloat(uint3(words[0], words[1], words[2]));
	frame.ObjectCount = words[3];
	frame.Stamp = words[4];
	frame.ActiveInstances = words[5];
	frame.MissingInstances = words[6];
	frame.WaitingInstances = words[7];
	frame.Tlas = words[8];
	frame.Objects = words[9];
	frame.MovingInstances = words[10];
	frame.Ranges = words[11];
	frame.Parts = words[12];
	return frame;
}

float3 RayScene_ToAnchor(RaySceneFrame a_scene, float3 a_world) { return a_world - a_scene.Anchor; }

RayDesc RayScene_Ray(float3 a_origin, float3 a_direction, float a_from, float a_to)
{
	RayDesc ray;
	ray.Origin = a_origin;
	ray.Direction = a_direction;
	ray.TMin = a_from;
	ray.TMax = a_to;
	return ray;
}

RaySceneObject RayScene_Object(RaySceneFrame a_scene, uint a_slot)
{
	StructuredBuffer<RaySceneObject> objects = ResourceDescriptorHeap[a_scene.Objects];
	return objects[a_slot];
}

RaySceneTriangle RayScene_FetchTriangle(RaySceneFrame a_scene, RaySceneObject a_object, uint a_range, uint a_primitive)
{
	uint first = a_primitive * 3;
	uint2 positions = 0;
	const bool deformed = (a_object.Layout & kRaySceneLayoutDeformed) != 0;
	if (deformed) {
		StructuredBuffer<RayScenePart> parts = ResourceDescriptorHeap[a_scene.Parts];
		const RayScenePart part = parts[a_object.Ranges - 1 + a_range];
		a_object.Vertices = part.Vertices;
		a_object.Indices = part.Indices;
		a_object.Layout = part.Layout;
		positions = part.Positions;
	} else if (a_object.Ranges) {
		StructuredBuffer<uint> ranges = ResourceDescriptorHeap[a_scene.Ranges];
		first += ranges[a_object.Ranges - 1 + a_range];
	}
	const uint normalAt = ((a_object.Layout >> 25) & 0x1F) * 4;
	const uint stride = a_object.Layout & 0xFF, uvAt = (a_object.Layout >> 8) & 0xFF, colourAt = (a_object.Layout >> 16) & 0xFF;
	RaySceneTriangle triangle_;
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		const uint at = a_object.Indices.y + (first + i) * 2;
		const uint pair = DeviceLoad(uint, uint2(a_object.Indices.x, at & ~3u));
		const uint index = (at & 2) ? pair >> 16 : pair & 0xFFFF;
		const DeviceRef vertex_ = DeviceRefAdd(a_object.Vertices, index * stride);
		DeviceRef position = vertex_;
		if (deformed)
			position = DeviceRefAdd(positions, index * 12);
		triangle_.Position[i] = asfloat(DeviceLoad(uint3, position));
		float2 uv = 0.0f;
		if (uvAt != 0xFF) {
			const uint packed = DeviceLoad(uint, DeviceRefAdd(vertex_, uvAt));
			uv = float2(f16tof32(packed & 0xFFFF), f16tof32(packed >> 16));
		}
		triangle_.Uv[i] = uv * a_object.Texcoord.zw + a_object.Texcoord.xy;
		triangle_.Normal[i] = 0.0f;
		if (normalAt != 0) {
			const uint packed = DeviceLoad(uint, DeviceRefAdd(vertex_, normalAt));
			triangle_.Normal[i] = float3(packed & 0xFF, (packed >> 8) & 0xFF, (packed >> 16) & 0xFF) / 255.0f * 2.0f - 1.0f;
		}
		triangle_.Alpha[i] = 1.0f;
		if ((a_object.Flags & kRaySceneObjectVertexAlpha) && colourAt != 0xFF)
			triangle_.Alpha[i] = (DeviceLoad(uint, DeviceRefAdd(vertex_, colourAt)) >> 24) / 255.0f;
	}
	return triangle_;
}

float2 RayScene_Interpolate(float2 a_values[3], float2 a_bary) { return a_values[0] * (1.0f - a_bary.x - a_bary.y) + a_values[1] * a_bary.x + a_values[2] * a_bary.y; }
float RayScene_Interpolate(float a_values[3], float2 a_bary) { return a_values[0] * (1.0f - a_bary.x - a_bary.y) + a_values[1] * a_bary.x + a_values[2] * a_bary.y; }

// The mip whose texels are as wide on the triangle as the ray is there. a_width is the ray's width at the hit in world units. How
// slanted the surface is does not count, as with an anisotropic sampler.
float RayScene_Lod(RaySceneTriangle a_triangle, float3x4 a_toWorld, float2 a_size, float a_width)
{
	const float3 a = mul((float3x3)a_toWorld, a_triangle.Position[1] - a_triangle.Position[0]);
	const float3 b = mul((float3x3)a_toWorld, a_triangle.Position[2] - a_triangle.Position[0]);
	const float2 u = (a_triangle.Uv[1] - a_triangle.Uv[0]) * a_size, v = (a_triangle.Uv[2] - a_triangle.Uv[0]) * a_size;
	const float texels = abs(u.x * v.y - u.y * v.x), area = length(cross(a, b));
	return max(0.0f, 0.5f * log2(max(texels, 1.0e-12f) / max(area, 1.0e-12f)) + log2(max(a_width, 1.0e-6f)));
}

// How far a cutout's alpha is above its reference at a point of a triangle. The surface is there where this is not negative.
float RayScene_AlphaMargin(RaySceneObject a_object, RaySceneTriangle a_triangle, float2 a_bary, float a_lod, float2 a_offset)
{
	Texture2D<float4> colour = ResourceDescriptorHeap[NonUniformResourceIndex(a_object.Texture)];
	SamplerState sampler_ = SamplerDescriptorHeap[NonUniformResourceIndex(a_object.Sampler)];
	const float alpha = colour.SampleLevel(sampler_, RayScene_Interpolate(a_triangle.Uv, a_bary) + a_offset, a_lod).w;
	return alpha * RayScene_Interpolate(a_triangle.Alpha, a_bary) - a_object.AlphaRef;
}

float2 RayScene_TextureSize(RaySceneObject a_object)
{
	Texture2D<float4> colour = ResourceDescriptorHeap[NonUniformResourceIndex(a_object.Texture)];
	uint width, height;
	colour.GetDimensions(width, height);
	return float2(width, height);
}

bool RayScene_Covers(RaySceneFrame a_scene, uint a_slot, uint a_range, uint a_primitive, float2 a_bary, float3x4 a_toWorld, float a_width)
{
	const RaySceneObject object = RayScene_Object(a_scene, a_slot);
	const RaySceneTriangle triangle_ = RayScene_FetchTriangle(a_scene, object, a_range, a_primitive);
	const float lod = RayScene_Lod(triangle_, a_toWorld, RayScene_TextureSize(object), a_width);
	return RayScene_AlphaMargin(object, triangle_, a_bary, lod, 0.0f) >= 0.0f;
}

// The nearest hit. a_flags takes the culling flags; objects drawn two-sided are never culled. a_mask is what the ray looks for: any of
// kRaySceneAll, kRaySceneEffects and so on. a_spread is the ray's width per unit of distance: a pixel's angle for a camera's ray, more
// for a rough reflection or a diffuse bounce.
bool RayScene_Trace(RaySceneFrame a_scene, RayDesc a_ray, uint a_flags, uint a_mask, float a_spread, out RaySceneHit a_hit)
{
	RaytracingAccelerationStructure tlas = ResourceDescriptorHeap[a_scene.Tlas];
	RayQuery<RAY_FLAG_NONE> query;
	query.TraceRayInline(tlas, a_flags, a_mask, a_ray);
	while (query.Proceed())
		if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
			RayScene_Covers(a_scene, query.CandidateInstanceID(), query.CandidateGeometryIndex(), query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(), query.CandidateObjectToWorld3x4(),
				a_spread * query.CandidateTriangleRayT()))
			query.CommitNonOpaqueTriangleHit();
	a_hit = (RaySceneHit)0;
	if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
		return false;
	a_hit.Object = query.CommittedInstanceID();
	a_hit.Range = query.CommittedGeometryIndex();
	a_hit.Primitive = query.CommittedPrimitiveIndex();
	a_hit.Bary = query.CommittedTriangleBarycentrics();
	a_hit.T = query.CommittedRayT();
	a_hit.FrontFace = query.CommittedTriangleFrontFace();
	a_hit.ToWorld = query.CommittedObjectToWorld3x4();
	return true;
}

// The nearest hit without a texture lookup. a_mask says what cutouts are: kRaySceneOpaque leaves them out, kRaySceneAll takes them as
// solid.
bool RayScene_TraceOpaque(RaySceneFrame a_scene, RayDesc a_ray, uint a_flags, uint a_mask, out RaySceneHit a_hit)
{
	RaytracingAccelerationStructure tlas = ResourceDescriptorHeap[a_scene.Tlas];
	RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
	query.TraceRayInline(tlas, a_flags, a_mask, a_ray);
	query.Proceed();
	a_hit = (RaySceneHit)0;
	if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
		return false;
	a_hit.Object = query.CommittedInstanceID();
	a_hit.Range = query.CommittedGeometryIndex();
	a_hit.Primitive = query.CommittedPrimitiveIndex();
	a_hit.Bary = query.CommittedTriangleBarycentrics();
	a_hit.T = query.CommittedRayT();
	a_hit.FrontFace = query.CommittedTriangleFrontFace();
	a_hit.ToWorld = query.CommittedObjectToWorld3x4();
	return true;
}

// Whether anything a_mask names is in the way. It stops at the first hit, so it is cheaper than RayScene_Trace.
bool RayScene_Occluded(RaySceneFrame a_scene, RayDesc a_ray, uint a_flags, uint a_mask, float a_spread)
{
	RaytracingAccelerationStructure tlas = ResourceDescriptorHeap[a_scene.Tlas];
	RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
	query.TraceRayInline(tlas, a_flags, a_mask, a_ray);
	while (query.Proceed())
		if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
			RayScene_Covers(a_scene, query.CandidateInstanceID(), query.CandidateGeometryIndex(), query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(), query.CandidateObjectToWorld3x4(),
				a_spread * query.CandidateTriangleRayT()))
			query.CommitNonOpaqueTriangleHit();
	return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

// Both, for solid surfaces.
bool RayScene_Trace(RaySceneFrame a_scene, RayDesc a_ray, uint a_flags, float a_spread, out RaySceneHit a_hit) { return RayScene_Trace(a_scene, a_ray, a_flags, kRaySceneAll, a_spread, a_hit); }
bool RayScene_Occluded(RaySceneFrame a_scene, RayDesc a_ray, uint a_flags, float a_spread) { return RayScene_Occluded(a_scene, a_ray, a_flags, kRaySceneAll, a_spread); }

// What a hit's surface is like, as far as the ray scene knows. The rest of the material is in DCLF's row of RaySceneObject::Material.
struct RaySceneSurface
{
	uint Kind;               // kRaySceneSurface*
	uint Flags;              // kRaySceneObject*
	uint Material;           // DCLF's material slot
	float3 Colour;           // the colour texture's, as stored. 1 without one. A landscape's other layers are not in it.
	float Opacity;           // 1 where it hides what is behind it. An effect's shader may change it further.
	float3 Normal;           // of the vertices, or of the triangle where they have none. On the side the ray came from. No normal map.
	float3 TriangleNormal;   // likewise
	float2 Uv;
	float Lod;               // the mip Colour is from
};

// a_width is the ray's width at the hit: its spread times the distance.
RaySceneSurface RayScene_SurfaceAt(RaySceneFrame a_scene, RayDesc a_ray, RaySceneHit a_hit, float a_width)
{
	const RaySceneObject object = RayScene_Object(a_scene, a_hit.Object);
	const RaySceneTriangle triangle_ = RayScene_FetchTriangle(a_scene, object, a_hit.Range, a_hit.Primitive);
	RaySceneSurface surface = (RaySceneSurface)0;
	surface.Kind = RayScene_SurfaceKind(object);
	surface.Flags = object.Flags;
	surface.Material = object.Material;
	surface.Uv = RayScene_Interpolate(triangle_.Uv, a_hit.Bary);
	surface.Colour = 1.0f;
	surface.Opacity = object.Opacity;
	if (object.Texture != 0) {
		surface.Lod = RayScene_Lod(triangle_, a_hit.ToWorld, RayScene_TextureSize(object), a_width);
		Texture2D<float4> colour = ResourceDescriptorHeap[NonUniformResourceIndex(object.Texture)];
		SamplerState sampler_ = SamplerDescriptorHeap[NonUniformResourceIndex(object.Sampler)];
		const float4 texel = colour.SampleLevel(sampler_, surface.Uv, surface.Lod);
		surface.Colour = texel.xyz;
		if (object.Flags & kRaySceneObjectSeeThrough)
			surface.Opacity *= texel.w * RayScene_Interpolate(triangle_.Alpha, a_hit.Bary);
	}
	const float3 a = mul((float3x3)a_hit.ToWorld, triangle_.Position[1] - triangle_.Position[0]);
	const float3 b = mul((float3x3)a_hit.ToWorld, triangle_.Position[2] - triangle_.Position[0]);
	const float3 across = cross(a, b);
	surface.TriangleNormal = across / max(length(across), 1.0e-20f) * (dot(across, a_ray.Direction) > 0.0f ? -1.0f : 1.0f);
	const float3 smooth = mul((float3x3)a_hit.ToWorld, triangle_.Normal[0] * (1.0f - a_hit.Bary.x - a_hit.Bary.y) + triangle_.Normal[1] * a_hit.Bary.x + triangle_.Normal[2] * a_hit.Bary.y);
	const float size = length(smooth);
	surface.Normal = size > 1.0e-6f ? smooth / size * (a_hit.FrontFace ? 1.0f : -1.0f) : surface.TriangleNormal;
	return surface;
}

// The colours of a triangle's vertices, 1 where the mesh has none.
void RayScene_FetchColours(RaySceneFrame a_scene, RaySceneObject a_object, uint a_range, uint a_primitive, out float4 a_colours[3], out float4 a_weights[2][3])
{
	uint first = a_primitive * 3;
	if (a_object.Layout & kRaySceneLayoutDeformed) {
		StructuredBuffer<RayScenePart> parts = ResourceDescriptorHeap[a_scene.Parts];
		const RayScenePart part = parts[a_object.Ranges - 1 + a_range];
		a_object.Vertices = part.Vertices;
		a_object.Indices = part.Indices;
		a_object.Layout = part.Layout;
	} else if (a_object.Ranges) {
		StructuredBuffer<uint> ranges = ResourceDescriptorHeap[a_scene.Ranges];
		first += ranges[a_object.Ranges - 1 + a_range];
	}
	const uint stride = a_object.Layout & 0xFF, colourAt = (a_object.Layout >> 16) & 0xFF, weightsAt = a_object.Shading & kRaySceneShadingLandWeights;
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		const uint at = a_object.Indices.y + (first + i) * 2;
		const uint pair = DeviceLoad(uint, uint2(a_object.Indices.x, at & ~3u));
		const DeviceRef vertex_ = DeviceRefAdd(a_object.Vertices, ((at & 2) ? pair >> 16 : pair & 0xFFFF) * stride);
		a_colours[i] = 1.0f;
		a_weights[0][i] = a_weights[1][i] = 0.0f;
		if (colourAt != 0xFF) {
			const uint packed = DeviceLoad(uint, DeviceRefAdd(vertex_, colourAt));
			a_colours[i] = float4((packed >> uint4(0, 8, 16, 24)) & 0xFF) / 255.0f;
		}
		if (weightsAt != 0) {
			const uint2 packed = DeviceLoad(uint2, DeviceRefAdd(vertex_, weightsAt));
			a_weights[0][i] = float4((packed.x >> uint4(0, 8, 16, 24)) & 0xFF) / 255.0f;
			a_weights[1][i] = float4((packed.y >> uint4(0, 8, 16, 24)) & 0xFF) / 255.0f;
		}
	}
}
float4 RayScene_Interpolate(float4 a_values[3], float2 a_bary) { return a_values[0] * (1.0f - a_bary.x - a_bary.y) + a_values[1] * a_bary.x + a_values[2] * a_bary.y; }

#endif  // CS_ORG_BINDLESS

#endif  // __RAY_SCENE_DEPENDENCY_HLSL__
