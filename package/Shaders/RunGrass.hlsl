// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

#define PHYSSKY_CACHED_DIRLIGHT_TR

// Drawcall Limit Fix's grass is a visibility buffer (Features/Grass/GrassLayout.h). The Z-prepass (RENDER_DEPTH) writes each pixel's
// instance and triangle with its depth. A fullscreen draw per colour program, the resolve, then shades the pixels, running the vertex
// stage's code for the triangle's three vertices in its pixel stage.
// The Z-prepass is a multi-draw a phase with one draw for each bucket's tier. The instances from firstInstance on are the visible list's
// entries, and the base vertex carries the draw slot. Both stages reach every table through the draw row's buffer view refs and take
// textures from the descriptor heap. DCLFGrassStatics sets the engine's per-pass blocks from the rows, so nothing is bound per draw.
#define DCLF_PULLED_ROWS
// A family's push data is its own (below), not DCLFObjects.hlsli's, which Light Limit Fix's header would include.
#undef DCLF_BINDLESS
#if defined(RENDER_DEPTH)
// Texture feedback would report fragments that end up hidden, because this stage tests depth after its alpha test.
#	undef DCLF_TEX_FEEDBACK
#endif
// DrawLayout.h, kDrawPushBinding: the draw row's ref and the colour program (0 base, 1 TruePBR).
cbuffer DCLFGrassPush : register(b190)
{
	uint2 DCLFGrassDrawAddress : packoffset(c0.x);
	uint DCLFGrassProgram : packoffset(c0.z);
#if !defined(RENDER_DEPTH)
	uint DCLFGrassIds : packoffset(c1.x);
	uint DCLFGrassDepth : packoffset(c1.y);
	uint2 DCLFGrassDraws : packoffset(c1.z);
	float2 DCLFGrassViewportRcp : packoffset(c2.x);
	float2 DCLFGrassDepthRange : packoffset(c2.z);
	uint DCLFGrassFrontCCW : packoffset(c3.x);
#endif
#if !defined(__spirv__) && !defined(DCLF_START_INSTANCE)
	// SV_InstanceID does not count the draw's first instance on D3D12, so GrassArgsCS stores it here for each draw (kDrawPushInstance).
	// Shader Model 6.8 has SV_StartInstanceLocation instead (DCLF_START_INSTANCE).
	uint DCLFGrassInstanceWord : packoffset(c5.w);
#endif
};
#if !defined(RENDER_DEPTH)
// Neighbouring pixels of the resolve read different meshes' buffers. The tables' refs stay uniform.
#	include "Common/DeviceRef.hlsli"
ByteAddressBuffer DCLFGrassMeshBuffer(DeviceRef a_ref)
{
	return ResourceDescriptorHeap[NonUniformResourceIndex(a_ref.x)];
}
#	define DCLFStreamLoad(T, a_ref) DCLFGrassMeshBuffer(a_ref).Load<T>((a_ref).y)
#endif
#include "Common/DCLFVertexPull.hlsli"
#include "DrawcallLimitFix/Features/Grass/GrassLayout.hlsli"
// The compiler drops the loads of the fields that a caller does not read.
DrawRow DCLFGrassDraw() { return DeviceLoad(DrawRow, DCLFGrassDrawAddress); }

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#define DEFERRED

#ifdef GRASS_LIGHTING
#	define GRASS
#endif  // GRASS_LIGHTING

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if defined(VSHADER) || !defined(RENDER_DEPTH)
struct VS_INPUT
{
	float4 Position: POSITION0;
	float2 TexCoord: TEXCOORD0;
	float4 Normal: NORMAL0;
	float4 Color: COLOR0;
	float4 InstanceData1: TEXCOORD4;
	float4 InstanceData2: TEXCOORD5;
	float4 InstanceData3: TEXCOORD6;
	float4 InstanceData4: TEXCOORD7;
};
#endif

struct VS_OUTPUT
{
	float4 HPosition: SV_POSITION0;
	float2 TexCoord: TEXCOORD0;
#if defined(RENDER_DEPTH)
	float Fade: TEXCOORD2;
#else
	// Fade shares the otherwise unused color alpha component.
	float4 Color: COLOR0;
	float3 WorldPosition: POSITION1;
	float3 PreviousWorldPosition: POSITION2;
#	ifdef GRASS_LIGHTING
	float4 VertexNormal: POSITION4;
	// Unnormalized clump direction for rounded shading.
	float3 ClumpNormal: POSITION5;
#	else
	float DirLightAngle: TEXCOORD1;
#	endif
	float4 DirLightAndSkyVis: TEXCOORD5;
#	if defined(SKYLIGHTING)
	float4 SkylightingSH: TEXCOORD7;
#	endif
#endif
#if defined(RENDER_DEPTH)
	// The diffuse, the sampler (15 bits) with a complex diffuse's bit and the vertex's lead (16 bits) above it, the alpha reference, and the
	// instance slot + 1. A flat value is its triangle's leading vertex's on both APIs, so the lead names the triangle.
	nointerpolation uint4 BucketPixel: TEXCOORD12;
#else
	// With the kDCLFGrassPacked* bits above it.
	nointerpolation uint Bucket: TEXCOORD11;
#endif
};

#if !defined(RENDER_DEPTH)
static const uint kDCLFGrassPackedBucketMask = 0xFFFFu;
static const uint kDCLFGrassPackedComplex = 1u << 16;
static const uint kDCLFGrassPackedFar = 1u << 17;
static const uint kDCLFGrassPackedTierShift = 18;
#	define GRASS_IS_FAR(a_input) (((a_input).Bucket & kDCLFGrassPackedFar) != 0)
#	define GRASS_TIER(a_input) ((a_input).Bucket >> kDCLFGrassPackedTierShift)
#	define GRASS_LOD_TIER(a_input) float(GRASS_TIER(a_input))
#	define GRASS_BUCKET(a_input) ((a_input).Bucket & kDCLFGrassPackedBucketMask)
#	define GRASS_IS_COMPLEX(a_input) (((a_input).Bucket & kDCLFGrassPackedComplex) != 0)
#	define GRASS_LOD_BRIGHTNESS(a_input) GetLODBrightness(GRASS_LOD_TIER(a_input))
#endif

// PerGeometry's values that DCLF's draws read, from the draw row, and ScaleMask and WindVector.xy (the shapes' rotation) from the bucket's.
// DCLFGrassStatics sets them first in both stages' main.
static float4 FogNearColor;  // only w: the row's dirLightColor.w
static float3 WindVector;
static float3 DirLightDirection;
static float3 DirLightColor;
static float3 AmbientColor;
static float3 ScaleMask;

static DeviceRef DCLFGrassBucketAddress;
static uint DCLFGrassBucketFlags;
BucketRow DCLFGrassBucket() { return DeviceLoad(BucketRow, DCLFGrassBucketAddress); }
// A bucket's word for one tier, by the offset of the first tier's.
uint DCLFGrassTierWord(uint a_offset, uint a_tier) { return DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketAddress, a_offset + 4 * a_tier)); }

void DCLFGrassStatics(uint a_bucket)
{
	const DrawRow draw = DCLFGrassDraw();
	DCLFGrassBucketAddress = DeviceRefAdd(draw.buckets, a_bucket * sizeof(BucketEntry));
	const BucketRow bucket = DCLFGrassBucket();
	DCLFGrassBucketFlags = bucket.flags;
	// The shared wind's direction when w is set, else the shapes' own. Underwater grass keeps its own waves and takes no wind strength either.
	const bool underwater = (bucket.flags & kBucketUnderwater) != 0;
	WindVector.xy = draw.windVector.w != 0.0 && !underwater ? draw.windVector.xy : bucket.windDirection;
	WindVector.z = underwater ? draw.wind.engineStrength : draw.windVector.z;
	DirLightDirection = draw.dirLightDirection.xyz;
	DirLightColor = draw.dirLightColor.xyz;
	FogNearColor = float4(0, 0, 0, draw.dirLightColor.w);
	AmbientColor = draw.ambientColor.xyz;
	ScaleMask = bucket.scaleMask;
	Permutation::ExtraShaderDescriptor = (DCLFGrassBucketFlags & kBucketSphereNormal) ? Permutation::ExtraFlags::GrassSphereNormal : 0;
}

#if defined(VSHADER) || !defined(RENDER_DEPTH)

#	ifdef GRASS_COLLISION
Texture2D<float4> GrassCollisionTexture()
{
	Texture2D<float4> t = ResourceDescriptorHeap[DCLFGrassDraw().collisionIndex];
	return t;
}
#		define GRASS_COLLISION_REGULAR_GRASS
#		if defined(RENDER_DEPTH)
#			define GRASS_COLLISION_CURRENT_ONLY
#		endif
#		include "GrassCollision\\GrassCollision.hlsli"
#		if defined(RENDER_DEPTH)
#			undef GRASS_COLLISION_CURRENT_ONLY
#		endif
#		undef GRASS_COLLISION_REGULAR_GRASS
void DCLFGrassCollisionStatics()
{
	const DrawRow draw = DCLFGrassDraw();
	GrassCollision::PosOffset = draw.collisionOffset;
	GrassCollision::ArrayOrigin = draw.collisionOrigin;
}
#	endif  // GRASS_COLLISION

#	if !defined(RENDER_DEPTH)
float GetLODBrightness(float tier)
{
	const float brightness = tier > 1.5 ? SharedData::grassLightingSettings.FarLODBrightness : SharedData::grassLightingSettings.MidLODBrightness;
	return lerp(1.0, brightness, saturate(tier));
}

float3 GetGrassSunColor()
{
#		if defined(GRASS_LIGHTING)
	float3 sunColor = SharedData::DirLightColor.xyz;
#		else
	float3 sunColor = DirLightColor;
#			if defined(ENABLE_LL)
	sunColor = SharedData::DirLightColor.xyz;
#			elif defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		sunColor = SharedData::DirLightColor.xyz;
#			endif
#		endif
	return Color::DirectionalLight(sunColor);
}

#	endif

#	ifdef GRASS_LIGHTING
// The bounds fallback marks the canopy fully exposed.
float GetCanopyHeight(VS_INPUT input, float canopyHeight)
{
	return canopyHeight < 0.0 ? 1.0 : saturate(input.Position.z / max(canopyHeight, 1.0));
}

// A pivot below the root gives the clump a dome-shaped normal field.
float3 GetClumpNormal(VS_INPUT input, float canopyHeight)
{
	return input.Position.xyz + float3(0, 0, 0.5 * max(abs(canopyHeight), 1.0));
}

#	endif

// Grass Optimizations' instance path for one of DCLF's instances. a_frame is the cull's InstanceFrame (windCur, windPrev, fade, flags). It is
// precise throughout, because the resolve compares its depth with the Z-prepass's. Precise does not reach into a called function, so the
// instance transform is written out here.
VS_OUTPUT DCLFGrassVertex(VS_INPUT input, float3 a_origin, uint4 a_frame, uint a_bucket)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	vsout.TexCoord = input.TexCoord.xy;
#	if !defined(RENDER_DEPTH)
	vsout.Bucket = a_bucket;
#	endif
	const float windCur = asfloat(a_frame.x), windPrev = asfloat(a_frame.y), fade = asfloat(a_frame.z);

	precise float3 inputPosition = input.Position.xyz * (input.InstanceData4.yyy * ScaleMask.xyz + float3(1, 1, 1));
	precise float3 instancePosition;
	instancePosition.x = dot(input.InstanceData2.xyz, inputPosition);
	instancePosition.y = dot(input.InstanceData3.xyz, inputPosition);
	instancePosition.z = dot(float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w), inputPosition);
	precise float3 localPosition = input.InstanceData1.xyz + instancePosition;
	// Eye-relative first, so nothing rounds at world magnitude.
	precise float3 relativeOrigin = a_origin - FrameBuffer::CameraPosAdjust.xyz;
	precise float3 eyeRel = relativeOrigin + localPosition;

#	if !defined(RENDER_DEPTH)
	precise float3 previousEyeRel = (a_origin - FrameBuffer::CameraPreviousPosAdjust.xyz) + localPosition;
#	endif

#	ifdef GRASS_COLLISION
	[branch] if ((a_frame.w & kFrameCollision) != 0 && DCLFGrassDraw().collisionIndex != 0xFFFFFFFFu)
	{
		DCLFGrassCollisionStatics();
		precise float3 collisionCentre = relativeOrigin + input.InstanceData1.xyz;
		precise float3 displacement, previousDisplacement;
		GrassCollision::GetDisplacedPosition(input, eyeRel, collisionCentre, displacement, previousDisplacement);
		eyeRel += displacement;
#		if !defined(RENDER_DEPTH)
		previousEyeRel += previousDisplacement;
#		endif
	}
#	endif

	// Caps the sway by height, for meshes whose vertex alpha is high down to the ground.
	const uint lodTier = a_frame.w & kFrameTierMask;
	precise float swayWeight = input.Color.w * input.Color.w;
	[branch] if (DCLFGrassBucketFlags & (kBucketPinBase << lodTier))
	{
		const float swayCanopy = asfloat(DCLFGrassTierWord(kBucketCanopyHeight, lodTier));
		swayWeight = min(swayWeight, saturate(input.Position.z / max(abs(swayCanopy), 1.0)));
	}
	precise float vertexTerm = WindVector.z * (0.5 * swayWeight);
	eyeRel += float3(WindVector.xy, 0) * (windCur * vertexTerm);
	precise float4 projSpacePosition = mul(FrameBuffer::CameraViewProj, float4(eyeRel, 1.0));
	vsout.HPosition = projSpacePosition;

#	if defined(RENDER_DEPTH)
	vsout.Fade = fade;
#	else
	previousEyeRel += float3(WindVector.xy, 0) * (windPrev * vertexTerm);
	vsout.Color = float4(input.Color.xyz, fade);
#		ifndef GRASS_LIGHTING
	float3 instanceNormal = float3(input.InstanceData2.z, input.InstanceData3.zw);
	vsout.DirLightAngle = dot(DirLightDirection.xyz, instanceNormal);
#		endif
	vsout.WorldPosition = eyeRel;
	vsout.PreviousWorldPosition = previousEyeRel;
	vsout.Bucket |= (a_frame.w & kFrameSimpleShading) != 0 ? kDCLFGrassPackedFar : 0u;
	vsout.Bucket |= lodTier << kDCLFGrassPackedTierShift;
#		ifdef GRASS_LIGHTING
	float3x3 world3x3 = float3x3(input.InstanceData2.xyz, input.InstanceData3.xyz, float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w));
	vsout.VertexNormal.xyz = mul(world3x3, input.Normal.xyz * 2.0 - 1.0);
	const float canopyHeight = asfloat(DCLFGrassTierWord(kBucketCanopyHeight, lodTier));
	vsout.VertexNormal.w = GetCanopyHeight(input, canopyHeight);
	vsout.ClumpNormal = mul(world3x3, GetClumpNormal(input, canopyHeight));
#		endif
#	endif

	return vsout;
}

TextureRow DCLFGrassTextures(uint a_tier) { return DeviceLoad(TextureRow, DeviceRefAdd(DCLFGrassBucketAddress, kBucketTextures + sizeof(TextureRow) * a_tier)); }

// The pixel stages' values, made per vertex so they need not read the bucket's row: the tier's diffuse, the sampler, the alpha reference
// and the complex grass test (a normal map in the diffuse's lower half). The test reads the texel the row packs
// (GrassInstances::PackLayoutTexel), or the diffuse's own last-row texel when it has none. A True PBR diffuse is never an atlas.
uint4 DCLFGrassPixelValues(uint a_tier)
{
	const TextureRow textures = DCLFGrassTextures(a_tier);
	const BucketRow bucket = DCLFGrassBucket();
#	if defined(RENDER_DEPTH)
	const uint samplerIndex = bucket.depthSampler;
#	else
	const uint samplerIndex = bucket.colourSampler;
#	endif
	uint complex = 0;
#	if defined(GRASS_LIGHTING)
	const uint packedTexel = textures.layoutTexel;
	float3 layoutTexel;
	[branch] if (packedTexel >> 31)
		layoutTexel = float3(packedTexel & 1023u, (packedTexel >> 10) & 1023u, (packedTexel >> 20) & 1023u) / 1023.0;
	else
	{
		Texture2D<float4> diffuse = ResourceDescriptorHeap[NonUniformResourceIndex(textures.diffuseIndex)];
		float x, y;
		diffuse.GetDimensions(x, y);
		layoutTexel = diffuse.Load(int3(0, (int)y - 1, 0)).xyz;
	}
	const float3 complexTest = layoutTexel * 2.0 - 1.0;
	// Reject diffuse texels that resemble unit normals but point below the surface.
	complex = (complexTest.z > 0.0 && abs(length(complexTest) - 1.0) < SharedData::grassLightingSettings.ComplexGrassThreshold) ? 1u : 0u;
#	endif
	return uint4(textures.diffuseIndex, samplerIndex, asuint(bucket.alphaRef), complex);
}

struct DCLFGrassInstance
{
	ShapeRow shape;
	uint4 frame;
};
DCLFGrassInstance DCLFGrassInstanceAt(uint a_index)
{
	DCLFGrassInstance instance;
	const DrawRow draw = DCLFGrassDraw();
	const uint shapeSlot = DeviceLoad(uint, DeviceRefAdd(draw.owners, 4 * a_index));
	instance.shape = DeviceLoad(ShapeRow, DeviceRefAdd(draw.shapes, sizeof(ShapeRow) * shapeSlot));
	const InstanceFrame frame = DeviceLoad(InstanceFrame, DeviceRefAdd(draw.frame, sizeof(InstanceFrame) * a_index));
	instance.frame = uint4(asuint(f16tof32(frame.wind)), asuint(f16tof32(frame.wind >> 16)), asuint(float(frame.fadeFlags & 0xFFFFu) / 65535.0), frame.fadeFlags >> 16);
	return instance;
}

// The engine's instance record (TEXCOORD4-7, R16G16B16A16_FLOAT each).
void DCLFGrassInstanceData(uint a_index, inout VS_INPUT a_input)
{
	const DeviceRef record = DeviceRefAdd(DCLFGrassDraw().instances, kInstanceBytes * a_index);
	const uint4 low = DeviceLoad(uint4, record, 16);
	const uint4 high = DeviceLoad(uint4, DeviceRefAdd(record, 16), 16);
	a_input.InstanceData1 = float4(DCLFHalf2(low.x), DCLFHalf2(low.y));
	a_input.InstanceData2 = float4(DCLFHalf2(low.z), DCLFHalf2(low.w));
	a_input.InstanceData3 = float4(DCLFHalf2(high.x), DCLFHalf2(high.y));
	a_input.InstanceData4 = float4(DCLFHalf2(high.z), DCLFHalf2(high.w));
}

MeshRow DCLFGrassMesh(uint a_slot) { return DeviceLoad(MeshRow, DeviceRefAdd(DCLFGrassDraw().meshes, sizeof(MeshRow) * a_slot)); }

void DCLFGrassMeshVertex(MeshRow a_mesh, uint a_vertex, inout VS_INPUT a_input)
{
	DCLFDrawVertexLayout = a_mesh.vertexDesc;
	DCLFStream first, second;
	first.address = a_mesh.vertexRef;
	first.stride = a_mesh.vertexStride;
	second.address = DeviceRef(0, 0);
	second.stride = 0;
	DCLFStreamsAt(a_vertex, first, second);
	a_input.Position = DCLFPullPosition(first, second);
	a_input.TexCoord = DCLFPullHalf2(1, first, second);
	a_input.Normal = DCLFPullUnorm4(3, 0, first, second);
	a_input.Color = DCLFPullUnorm4(5, 0, first, second);
}

// The index arena's ranges (GrassIndicesCS): a mesh's R16 indices, then a word per lead with the lead's triangle in its low half. An index
// past the mesh's vertices is a copied vertex, whose number is in the high half.
struct DCLFGrassLeads
{
	DeviceRef words;
	uint vertexCount;
};
DCLFGrassLeads DCLFGrassLeadsOf(MeshRow a_mesh)
{
	DCLFGrassLeads leads;
	leads.words = DeviceRefAdd(DCLFGrassDraw().indexArena, 2 * (a_mesh.firstIndex + ((a_mesh.indexCount + 1) & ~1u)));
	leads.vertexCount = a_mesh.vertexCount;
	return leads;
}
uint DCLFGrassLeadWord(DCLFGrassLeads a_leads, uint a_lead) { return DeviceLoad(uint, DeviceRefAdd(a_leads.words, 4 * a_lead), 4); }
uint DCLFGrassVertexOf(DCLFGrassLeads a_leads, uint a_index)
{
	[branch] if (a_index >= a_leads.vertexCount) return DCLFGrassLeadWord(a_leads, a_index) >> 16;
	return a_index;
}

#	if !defined(RENDER_DEPTH)
#		if defined(VSHADER)
// Empty when the program draws no grass this frame (DrawsHeader::colourDraws).
float4 main(uint a_vertex : SV_VertexID) : SV_Position
{
	if (DeviceLoad(uint, DeviceRefAdd(DCLFGrassDraws, kColourDraws + 4 * DCLFGrassProgram), 4) == 0)
		return float4(0, 0, 0, 1);
	return float4(a_vertex == 1 ? 3.0 : -1.0, a_vertex == 2 ? 3.0 : -1.0, 0.0, 1.0);
}
#		endif
#	else
// The vertex offset holds the draw slot, bucket * 3 + tier, above 16 bits (GrassArgsCS). Vulkan's SV_VertexID includes that offset. D3D12's
// does not, and Shader Model 6.8 gives it as SV_StartVertexLocation. Below 6.8 the slot comes from the instance's own bucket and tier, a
// longer chain of loads.
#		if defined(DCLF_START_INSTANCE)
#			define DCLF_GRASS_START_VERTEX_INPUT , uint a_startVertex : SV_StartVertexLocation
#		else
#			define DCLF_GRASS_START_VERTEX_INPUT
#		endif
VS_OUTPUT main(uint a_vertex : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT DCLF_GRASS_START_VERTEX_INPUT)
{
#		if !defined(__spirv__) && !defined(DCLF_START_INSTANCE)
	a_instance += DCLFGrassInstanceWord;
#		endif
	DCLF_ADD_START_INSTANCE(a_instance);
	const uint index = DeviceLoad(uint, DeviceRefAdd(DCLFGrassDraw().visible, 4 * a_instance), 4);
	const DCLFGrassInstance instance = DCLFGrassInstanceAt(index);
#		if defined(__spirv__)
	uint drawSlot = a_vertex >> 16;
#		elif defined(DCLF_START_INSTANCE)
	uint drawSlot = a_startVertex >> 16;
#		else
	uint drawSlot = instance.shape.bucket * kTiers + (instance.frame.w & kFrameTierMask);
#		endif
#		if defined(DCLF_VERTEX_WAVE_ONE_DRAW)
	// The wave's lanes are one draw's (ShaderPrograms.cpp), so the rows are read once a wave.
	drawSlot = WaveReadLaneFirst(drawSlot);
#		endif
	const uint bucket = drawSlot / kTiers;
	const uint tier = drawSlot - bucket * kTiers;
	DCLFGrassStatics(bucket);
	const uint meshSlot = DCLFGrassTierWord(kBucketMesh, tier);
	if (meshSlot == kNoMesh)
		return (VS_OUTPUT)0;
	const MeshRow mesh = DCLFGrassMesh(meshSlot);
	VS_INPUT input;
	const uint lead = a_vertex & 0xFFFFu;
	const uint vertex = DCLFGrassVertexOf(DCLFGrassLeadsOf(mesh), lead);
	DCLFGrassMeshVertex(mesh, vertex, input);
	DCLFGrassInstanceData(index, input);
	VS_OUTPUT vsout = DCLFGrassVertex(input, instance.shape.origin, instance.frame, bucket);
	const uint4 values = DCLFGrassPixelValues(tier);
	vsout.BucketPixel = uint4(values.x, values.y | (values.w << 15) | (lead << 16), values.z, index + 1);
	return vsout;
}
#	endif  // !RENDER_DEPTH

#endif  // VSHADER || !RENDER_DEPTH

typedef VS_OUTPUT PS_INPUT;

#ifdef GRASS_LIGHTING
struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
	float2 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
};
#else
struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
	float2 MotionVectors: SV_Target1;
	float4 Normal: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
};
#endif

#ifdef PSHADER
// a_uv's derivatives are the texture coordinate's times a_scale.
#	if !defined(RENDER_DEPTH)
// The pixel's screen derivatives, set by the resolve's main. The biased ones carry the mip bias, which SampleGrad does not take.
static float2 DCLFGrassUvDdx, DCLFGrassUvDdy, DCLFGrassBiasedUvDdx, DCLFGrassBiasedUvDdy;
static float3 DCLFGrassPositionDdx, DCLFGrassPositionDdy;
static float DCLFGrassMipScale;
#		define GRASS_SAMPLE(a_texture, a_sampler, a_uv, a_scale) a_texture.SampleGrad(a_sampler, a_uv, DCLFGrassBiasedUvDdx*(a_scale), DCLFGrassBiasedUvDdy*(a_scale))
#		define GRASS_FACE_NORMAL(a_position, a_view, a_fallback) PBR::GetThinSurfaceFaceNormal(DCLFGrassPositionDdx, DCLFGrassPositionDdy, a_view, a_fallback)
#		define GRASS_TBN(a_normal, a_position, a_uv) GrassLighting::CalculateTBN(a_normal, -DCLFGrassPositionDdx, -DCLFGrassPositionDdy, DCLFGrassUvDdx, DCLFGrassUvDdy)
#		define CAUSTICS_POSITION_DDX (DCLFGrassPositionDdx.xy * DCLFGrassMipScale)
#		define CAUSTICS_POSITION_DDY (DCLFGrassPositionDdy.xy * DCLFGrassMipScale)
#	else
#		define GRASS_SAMPLE(a_texture, a_sampler, a_uv, a_scale) a_texture.SampleBias(a_sampler, a_uv, SharedData::MipBias)
#	endif

// Descriptor heap indices. A multi-draw's waves may mix buckets, so they are non-uniform.
static uint DCLFGrassDiffuse, DCLFGrassSampler, DCLFGrassShadowMask;
static float AlphaTestRefRS;
Texture2D<float4> DCLFGrassTextureAt(uint a_index)
{
	Texture2D<float4> t = ResourceDescriptorHeap[NonUniformResourceIndex(a_index)];
	return t;
}
SamplerState DCLFGrassSamplerAt(uint a_index)
{
	SamplerState s = SamplerDescriptorHeap[NonUniformResourceIndex(a_index)];
	return s;
}
#	define SampBaseSampler DCLFGrassSamplerAt(DCLFGrassSampler)
// Physical Sky's sun transmittance reads the engine's s1 and s7. The bucket's linear sampler clamps where s7 wraps, which only differs at
// the LUT's edge texels.
#	define SampShadowMaskSampler SampBaseSampler
#	define SampPhysicalSkyWrapSampler SampBaseSampler
#	define TexBaseSampler DCLFGrassTextureAt(DCLFGrassDiffuse)
#	define TexShadowMaskSampler DCLFGrassTextureAt(DCLFGrassShadowMask)
#	if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
// TruePBR's material from the bucket's row, which GrassShared reads at capture.
static uint PBRFlags;
static float3 PBRParams1;  // roughness scale, specular level, emissive scale
static float4 PBRParams2;  // subsurface color, subsurface opacity
static float4 PBRParams3;  // fuzz color, fuzz weight
static float4 PBRParams4;  // subsurface balance, front/back specular weights, back roughness scale
static float4 PBRParams5;  // fuzz roughness (negative uses base roughness), displacement scale
static uint DCLFGrassNormal, DCLFGrassRmaos, DCLFGrassFeatures, DCLFGrassFuzz, DCLFGrassEmissive, DCLFGrassDisplacement, DCLFGrassPbrSampler;
#		define SampNormalSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#		define SampRMAOSSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#		define SampSubsurfaceSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#		define SampFuzzSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#		define SampEmissiveSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#		define TexNormalSampler DCLFGrassTextureAt(DCLFGrassNormal)
#		define TexRMAOSSampler DCLFGrassTextureAt(DCLFGrassRmaos)
#		define TexSubsurfaceSampler DCLFGrassTextureAt(DCLFGrassFeatures)
#		define TexFuzzSampler DCLFGrassTextureAt(DCLFGrassFuzz)
#		define TexEmissiveSampler DCLFGrassTextureAt(DCLFGrassEmissive)
#		define TexDisplacementSampler DCLFGrassTextureAt(DCLFGrassDisplacement)
#	endif

// Runs first in main. The depth stage reads no row.
void DCLFGrassPixelStatics(PS_INPUT a_input)
{
#	if defined(RENDER_DEPTH)
	DCLFGrassDiffuse = a_input.BucketPixel.x;
	DCLFGrassSampler = a_input.BucketPixel.y & 0x7FFFu;
	AlphaTestRefRS = asfloat(a_input.BucketPixel.z);
#	else
	DCLFGrassStatics(GRASS_BUCKET(a_input));
	const TextureRow textures = DCLFGrassTextures(GRASS_TIER(a_input));
	const BucketRow bucket = DCLFGrassBucket();
	DCLFGrassDiffuse = textures.diffuseIndex;
	DCLFGrassSampler = bucket.colourSampler;
	AlphaTestRefRS = bucket.alphaRef;
	DCLFGrassShadowMask = DCLFGrassDraw().shadowMaskIndex;
#		if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
	PBRFlags = bucket.pbrFlags;
	DCLFGrassNormal = textures.normalIndex;
	DCLFGrassRmaos = textures.rmaosIndex;
	DCLFGrassFeatures = textures.featuresIndex;
	DCLFGrassFuzz = textures.fuzzIndex;
	DCLFGrassEmissive = textures.emissiveIndex;
	DCLFGrassDisplacement = textures.displacementIndex;
	DCLFGrassPbrSampler = bucket.pbrSampler;
	PBRParams1 = bucket.pbrParams1.xyz * float3(1.0, 1.0, DCLFGrassDraw().emissiveScale);
	PBRParams2 = bucket.pbrParams2;
	PBRParams3 = bucket.pbrParams3;
	PBRParams4 = bucket.pbrParams4;
	PBRParams5 = float4(bucket.fuzzRoughness, bucket.pbrParams1.w, 0, 0);
#		endif
#	endif
}

#	if defined(DCLF_TEX_FEEDBACK)
#		include "Common/DCLFTextureFeedback.hlsli"
// A draw slot's word follows the material slots' (TextureFeedback::kSlots).
void DCLFGrassFeedback(PS_INPUT a_input, float2 a_uv, float2 a_scale, uint2 a_pixel)
{
	const float2 dx = DCLFGrassUvDdx * a_scale, dy = DCLFGrassUvDdy * a_scale;
	if (DCLFTextureFeedbackPixel(a_pixel))
		DCLFReportTexture(DCLFGrassDraw().feedback, 65536 + GRASS_BUCKET(a_input) * kTiers + GRASS_TIER(a_input), DCLFGrassBucketFlags >> kBucketTenancyShift, dx, dy);
}
#	endif

#	if !defined(RENDER_DEPTH)
bool IsFullShading(PS_INPUT input)
{
	return !GRASS_IS_FAR(input);
}
#	endif

#	if defined(SCREEN_SPACE_SHADOWS)
#		include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"
#	endif

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"
#	endif

#	define SampColorSampler SampBaseSampler

#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_SHADOW_VIS
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(SKYLIGHTING)
SamplerState DCLFGrassWrapSampler()
{
	SamplerState s = SamplerDescriptorHeap[DCLFGrassDraw().wrapSampler];
	return s;
}
#		define SKYLIGHTING_LINEAR_WRAP_SAMPLER DCLFGrassWrapSampler()
#		include "Common/Skylighting.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "Common/PhysicalSky/Common.hlsli"
#	endif

#	if defined(WATER_EFFECTS)
#		include "WaterEffects/WaterCaustics.hlsli"
#	endif

#	define LinearSampler SampBaseSampler

#	if defined(LIGHT_LIMIT_FIX)
float GetGrassLocalShadow(LightLimitFix::Light light, float3 positionWS, float noise, bool fullShading)
{
	return LightLimitFix::GetLocalShadow(LightLimitFix::LocalShadowMaps, LinearSampler, LightLimitFix::LocalShadows[light.localShadowIndex], light.localShadowIndex,
		positionWS, FrameBuffer::CameraPosAdjust.xyz, float3(0.0, 0.0, 0.0), false, noise,
		SharedData::lightLimitFixSettings.LocalShadowTexelSize, fullShading ? SharedData::lightLimitFixSettings.LocalShadowSamples : 1, SharedData::lightLimitFixSettings.LocalShadowFilterRadius);
}
#	endif

#	if !defined(RENDER_DEPTH)
#		if defined(EXP_HEIGHT_FOG)
#			include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		endif
#		include "Common/ShadowSampling.hlsli"

#		include "Common/GrassInstanceLighting.hlsli"
#	endif

#	if defined(RENDER_DEPTH)
// The instance slot + 1 (0: no grass) and the triangle's lead. SV_PrimitiveID would name the triangle too, but the hardware gives it by not
// sharing vertices between triangles.
uint2 main(PS_INPUT input) : SV_Target0
{
	DCLFGrassPixelStatics(input);
	const float2 uv = float2(input.TexCoord.x, input.TexCoord.y * ((input.BucketPixel.y & (1u << 15)) != 0 ? 0.5 : 1.0));
	if (input.Fade * GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, uv, 1.0).w - AlphaTestRefRS < 0)
		discard;
	return uint2(input.BucketPixel.w, input.BucketPixel.y >> 16);
}
#	elif defined(GRASS_LIGHTING)
#		include "Common/LightingEval.hlsli"
#		include "GrassLighting/GrassLighting.hlsli"

#		if defined(WETNESS_EFFECTS)
#			include "WetnessEffects/WetnessEffects.hlsli"

/** @brief GetSurfaceWetnessState's override: grass with simple shading takes the same wetness without the splashes, others -1 for none. */
float GetGrassRainWetness(float3 vertexNormal, bool fullShading)
{
	const float angle = saturate(max(SharedData::wetnessEffectsSettings.MinRainWetness, vertexNormal.z));
	return fullShading ? -1.0 : max(0.0, SharedData::wetnessEffectsSettings.Wetness * angle * SharedData::wetnessEffectsSettings.MaxRainWetness);
}
#		endif

#		if defined(TRUE_PBR)
PS_OUTPUT DCLFGrassShade(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;
	DCLFGrassPixelStatics(input);
#			if defined(DCLF_TEX_FEEDBACK)
	DCLFGrassFeedback(input, input.TexCoord.xy, 1.0, uint2(input.HPosition.xy));
#			endif
	psout.MotionVectors = MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1));

	float3 viewDirection = -normalize(input.WorldPosition.xyz);
	float3 vertexNormal = normalize(input.VertexNormal.xyz);
	float3 clumpNormal = normalize(input.ClumpNormal);
	float3 faceNormal = GRASS_FACE_NORMAL(input.WorldPosition.xyz, viewDirection, vertexNormal);
	const bool sphereNormal = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSphereNormal) != 0;
	// Winding keeps sidedness constant across interpolated blade normals.
	if (!sphereNormal && !frontFace)
		vertexNormal = -vertexNormal;

	const bool pbrDetail = IsFullShading(input);
	float2 uv = input.TexCoord.xy;
	float3 normal = vertexNormal;
	float4 rawRMAOS = float4(1, 0, 1, 0);
	[branch] if (pbrDetail)
	{
#			if defined(EXTENDED_MATERIALS)
		[branch] if (SharedData::extendedMaterialSettings.EnableParallax && PBRParams5.y > 0.0 &&
					 (PBRFlags & PBR::Flags::HasDisplacement) != 0)
		{
			// Offset UVs in the model's plane and limit the shift at grazing angles.
			float3 viewDirTS = mul(GRASS_TBN(faceNormal, input.WorldPosition.xyz, uv), viewDirection);
			float heightOffset = GRASS_SAMPLE(TexDisplacementSampler, SampNormalSampler, uv, 1.0).r - 0.5;
			float2 parallaxUV = uv + viewDirTS.xy * (0.02 * PBRParams5.y * heightOffset / lerp(0.3, 1.0, saturate(viewDirTS.z)));

			// This stage shades what the depth pass kept, so keep the original UVs when the offset crosses the cutout.
			float4 parallaxColor = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, parallaxUV, 1.0);
			bool insideCutout = input.Color.w * parallaxColor.w >= AlphaTestRefRS;

			parallaxUV = insideCutout ? parallaxUV : uv;
			uv = parallaxUV;
		}
#			endif
		float4 normalSample = GRASS_SAMPLE(TexNormalSampler, SampNormalSampler, uv, 1.0);
		float3x3 tbn = GRASS_TBN(vertexNormal, input.WorldPosition.xyz, input.TexCoord.xy);
		normal = normalize(mul(GrassLighting::TransformNormal(Math::ReconstructTwoChannelNormal(normalSample.xyz)), tbn));

		rawRMAOS = GRASS_SAMPLE(TexRMAOSSampler, SampRMAOSSampler, uv, 1.0) *
		           float4(PBRParams1.x, 1, 1, PBRParams1.y);
	}
	float4 baseColor = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, uv, 1.0);
	float3 linearBaseColor = Color::LambertAlbedo(ColorManagement::DiffuseToWorking(baseColor.xyz, true));

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	float grassBrightness = 1.0;
	if (SharedData::grassLightingSettings.OverrideComplexGrassSettings)
		grassBrightness *= SharedData::grassLightingSettings.BasicGrassBrightness;

	grassBrightness *= GRASS_LOD_BRIGHTNESS(input);
	linearBaseColor *= Color::PBRMaterialToLinear(grassBrightness.xxx);

	// Blend clump shading after constructing the normal-map basis.
	if (!sphereNormal) {
		normal = GrassLighting::GetClumpBlendedNormal(normal, clumpNormal);
	}

	MaterialProperties material = (MaterialProperties)0;
	material.ThinSurfaceSpecularWeight = saturate(frontFace ? PBRParams4.y : PBRParams4.z);
	material.Roughness = clamp(rawRMAOS.x * (frontFace ? 1.0f : PBRParams4.w), PBR::Constants::MinRoughness, PBR::Constants::MaxRoughness);
	material.Metallic = saturate(rawRMAOS.y);
	material.AO = rawRMAOS.z;

	float3 vertexColor = ColorManagement::PBRVertexColorToLinear(input.Color.xyz);
	float vertexAO = max(max(vertexColor.r, vertexColor.g), vertexColor.b);
	vertexColor = Color::LinearSRGBToWorking(vertexColor / max(vertexAO, EPSILON_DIVISION));

	material.BaseColor = Color::LinearToPBRMaterial(linearBaseColor * vertexColor);
	material.F0 = lerp(saturate(rawRMAOS.w), material.BaseColor, material.Metallic);
	material.BaseColor *= 1 - material.Metallic;
	material.Thickness = 1.0f;

	[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
	{
		material.SubsurfaceColor = PBRParams2.xyz;
		material.Thickness = PBRParams2.w;
		material.SubsurfaceBalance = PBRParams4.x;
		[branch] if (pbrDetail && (PBRFlags & PBR::Flags::HasFeatureTexture0) != 0)
		{
			float4 subsurface = GRASS_SAMPLE(TexSubsurfaceSampler, SampSubsurfaceSampler, uv, 1.0);
			material.SubsurfaceColor *= Color::Albedo(Color::LinearSRGBToWorking(subsurface.xyz)) * grassBrightness;
			material.Thickness *= subsurface.w;
		}
		else
		{
			material.SubsurfaceColor *= material.BaseColor;
		}
	}

	[branch] if (pbrDetail && (PBRFlags & PBR::Flags::Fuzz) != 0)
	{
		material.FuzzColor = Color::LinearSRGBToWorking(PBRParams3.xyz);
		material.FuzzWeight = PBRParams3.w;
		material.FuzzRoughness = PBRParams5.x;
		[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture1) != 0)
		{
			float4 fuzz = GRASS_SAMPLE(TexFuzzSampler, SampFuzzSampler, uv, 1.0);
			material.FuzzColor *= Color::LinearSRGBToWorking(fuzz.xyz);
			material.FuzzWeight *= fuzz.w;
		}
	}

	const float grassNdotV = clamp(abs(dot(normal, viewDirection)), EPSILON_DOT_CLAMP, 1.0f);
	material.Fuzz = PBR::CreateFuzzLayer(material, grassNdotV, pbrDetail);
	PBR::CacheFuzzLTC(material.Fuzz, normal, viewDirection, grassNdotV);

	float viewDepth = dot(FrameBuffer::CameraView[2], float4(input.WorldPosition.xyz, 1.0));
	float2 screenUV = input.HPosition.xy * SharedData::BufferDim.zw;
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);
	float3 dirLightColor = input.DirLightAndSkyVis.xyz;

#			if defined(WATER_EFFECTS) || defined(WETNESS_EFFECTS)
	float4 waterData = SharedData::GetWaterData(input.WorldPosition.xyz);
#			endif

#			if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(waterData, input.WorldPosition.xyz, input.HPosition.xy);
#			endif

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));
	float dirDetailedShadow = SharedData::InInterior ? 1.0 : shadowColor.x;

	float dirSoftShadow = dirDetailedShadow;
	float skylightingShadowVisibility = input.DirLightAndSkyVis.w;
#			if defined(SKYLIGHTING)
	float skylightingFade = Skylighting::GetFadeOutFactor(input.WorldPosition.xyz);
	sh2 skylightingSH = input.SkylightingSH;
	if (!SharedData::InInterior)
		dirSoftShadow = min(skylightingShadowVisibility, dirDetailedShadow);
#			endif

#			if defined(WETNESS_EFFECTS)
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewDepth);
	float waterHeight = waterData.w;
	float3 wetnessWorldPosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
#				if defined(SKYLIGHTING)
	float wetnessOcclusion = saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1)));
#				else
	float wetnessOcclusion = 1.0;
#				endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessWorldPosition, wetnessWorldPosition, normal, vertexNormal, waterHeight, wetnessOcclusion, nearFactor, GetGrassRainWetness(vertexNormal, pbrDetail), 0.0, false, false, (WetnessEffects::WallRainState)0);
	float wetnessPorosity = 1.0;
	WetnessEffects::ApplySurfaceWetnessAlbedo(material.BaseColor, wetnessState, wetnessPorosity);
#			endif

	PBR::ThinSurface grassSurface = PBR::CreateThinSurface(material, grassNdotV, pbrDetail);

	float3 wetnessDirectSpecularColor = 0;
	float dirFrontContactShadow = 1.0;
#			if defined(SCREEN_SPACE_SHADOWS)
	if (!SharedData::InInterior && pbrDetail)
		dirFrontContactShadow = ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise,
			dot(faceNormal, SharedData::DirLightDirection.xyz));
#			endif  // SCREEN_SPACE_SHADOWS

	float canopyVisibility = GrassLighting::GetCanopyVisibility(input.VertexNormal.w);
	float dirClumpVisibility = canopyVisibility * (sphereNormal ? 1.0 : GrassLighting::GetClumpLightVisibility(clumpNormal, SharedData::DirLightDirection.xyz));
	dirDetailedShadow = ColorManagement::SceneColor::ScaleByLinear(dirDetailedShadow * dirFrontContactShadow, dirClumpVisibility);
	dirSoftShadow = ColorManagement::SceneColor::ScaleByLinear(dirSoftShadow, dirClumpVisibility);

	float wrap = saturate(SharedData::grassLightingSettings.PBRWrappedLightingAmount);
	DirectLightingOutput totalLighting = (DirectLightingOutput)0;
	DirectContext dirContext = CreateGrassDirectContext(normal, vertexNormal, viewDirection,
		SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow, dirSoftShadow);
	dirContext.frontTransmissionVisibility = dirFrontContactShadow;
	dirContext.lightDisk = pbrDetail ? LightDisk::DirectionalSource() : float2(0.0, 1.0);
	DirectLightingOutput dirOutput;
	PBR::GetDirectLightInputThinSurface(dirOutput, dirContext, material, grassSurface, pbrDetail, wrap);
#			if defined(WETNESS_EFFECTS)
	if (pbrDetail)
		dirOutput.transmission *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow, dirOutput.diffuse, dirOutput.specular, wetnessDirectSpecularColor, dirContext.lightDisk);
#			endif
	totalLighting.diffuse += dirOutput.diffuse;
	totalLighting.specular += dirOutput.specular;
	totalLighting.transmission += dirOutput.transmission;

#			if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;
	if (LightLimitFix::GetClusterIndex(screenUV, viewDepth, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
#				if defined(SCREEN_SPACE_SHADOWS)
			const float localContactVisibility = ScreenSpaceShadows::GetLocalContactShadow(input.HPosition.xy, viewDepth);
#				endif
			[loop] for (uint i = 0; i < lightCount; ++i)
			{
				LightLimitFix::Light light = LightLimitFix::lights[LightLimitFix::lightList[lightOffset + i]];
				float3 lightVector = light.positionWS.xyz - input.WorldPosition.xyz;
				float distSq = dot(lightVector, lightVector);
				if (!(light.lightFlags & LightLimitFix::LightFlags::Lightning) && distSq >= light.radius * light.radius)
					continue;
				float lightDist = sqrt(distSq);
				float attenuation = LightLimitFix::GetAttenuation(lightDist, light);
				if (attenuation < 1e-5)
					continue;

				float3 lightColor = Color::PointLight(light.color.xyz) * attenuation * light.fade;
				float lightShadow = 1.0;
				[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
					lightShadow = GetGrassLocalShadow(light, input.WorldPosition.xyz, screenNoise, pbrDetail);
				else if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
					lightShadow = shadowColor[light.shadowLightIndex];
#				if defined(SCREEN_SPACE_SHADOWS)
				if (light.lightFlags & LightLimitFix::LightFlags::ContactShadow)
					lightShadow *= localContactVisibility;
#				endif

				float3 lightDirection = lightVector / max(lightDist, EPSILON_DIVISION);
				lightShadow = ColorManagement::SceneColor::ScaleByLinear(lightShadow, canopyVisibility * (sphereNormal ? 1.0 : GrassLighting::GetClumpLightVisibility(clumpNormal, lightDirection)));

				DirectContext pointContext = CreateGrassDirectContext(normal, vertexNormal, viewDirection,
					lightDirection, lightColor, lightShadow, lightShadow);
				DirectLightingOutput pointOutput;
				PBR::GetDirectLightInputThinSurface(pointOutput, pointContext, material, grassSurface, pbrDetail, wrap);
#				if defined(WETNESS_EFFECTS)
				if (pbrDetail)
					pointOutput.transmission *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, lightDirection, lightColor, lightShadow, pointOutput.diffuse, pointOutput.specular, wetnessDirectSpecularColor);
#				endif

				totalLighting.diffuse += pointOutput.diffuse;
				totalLighting.specular += pointOutput.specular;
				totalLighting.transmission += pointOutput.transmission;
			}
		}
	}
#			endif

	IndirectLobeWeights indirectLobes;
	IndirectContext indirectContext = CreateIndirectLightingContext(normal, vertexNormal, viewDirection);
	PBR::GetIndirectLobeWeightsThinSurface(indirectLobes, indirectContext, material, grassSurface);
	indirectLobes.diffuse = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.diffuse, canopyVisibility);
	indirectLobes.specular = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.specular, canopyVisibility);
	indirectLobes.frontTransmission = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.frontTransmission, canopyVisibility);
	indirectLobes.backTransmission = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.backTransmission, canopyVisibility);

	float3 wetnessReflectance = 0;
#			if defined(WETNESS_EFFECTS)
	if (pbrDetail)
		wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(indirectLobes.diffuse, indirectLobes.specular, wetnessState, viewDirection);
	indirectLobes.frontTransmission *= 1.0 - wetnessReflectance;
	indirectLobes.backTransmission *= 1.0 - wetnessReflectance;
#			endif

	float3 directColor = totalLighting.diffuse + totalLighting.transmission;
	float3 frontAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));
#			if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		frontAmbientColor = ImageBasedLighting::GetDiffuseIBL(frontAmbientColor, -normal, input.WorldPosition.xyz);
#			endif
	directColor += indirectLobes.diffuse * frontAmbientColor;
	float3 outputAlbedo = indirectLobes.diffuse;
	float3 directionalAmbientColor = frontAmbientColor * outputAlbedo;
#			if defined(SKYLIGHTING)
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, input.WorldPosition.xyz, normal, vertexAO, skylightingFade);
	[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, material.Thickness);
	Skylighting::ApplySkylighting(directColor, directionalAmbientColor, outputAlbedo, skylightingDiffuse);
#			endif

	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionWeight = side == 0 ? indirectLobes.frontTransmission : indirectLobes.backTransmission;
		[branch] if (any(transmissionWeight > 0.0f))
		{
			float3 transmissionNormal = side == 0 ? normal : -normal;
			float3 ambientColor = frontAmbientColor;
			if (side == 1) {
				ambientColor = Color::Ambient(max(0, SharedData::GetAmbient(transmissionNormal)));
#			if defined(IBL)
				if (SharedData::iblSettings.EnableIBL)
					ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, -transmissionNormal, input.WorldPosition.xyz);
#			endif
			}
			float3 transmittedAmbientColor = GetThinSurfaceTransmissionLighting(ambientColor, transmissionWeight, transmissionNormal,
				input.WorldPosition.xyz, vertexAO, material.Thickness
#			if defined(SKYLIGHTING)
				,
				skylightingSH,
				skylightingFade
#			endif
			);
			if (side == 1)
				transmittedAmbientColor = PBR::GetThinSurfaceBackAmbient(directionalAmbientColor, transmittedAmbientColor);
			directColor += transmittedAmbientColor;
			directionalAmbientColor += transmittedAmbientColor;
		}
	}
	// Deferred diffuse and GI use reflection albedo without transmission.

	[branch] if ((PBRFlags & PBR::Flags::HasEmissive) != 0)
	{
		float3 glowColor = ColorManagement::TextureToWorking(GRASS_SAMPLE(TexEmissiveSampler, SampEmissiveSampler, uv, 1.0).xyz, true) * SharedData::linearLightingSettings.glowmapMult;
		float3 emitVertexColor = PBR::ApplyVertexAOStrength(ColorManagement::PBRVertexColorToLinear(input.Color.xyz), SharedData::truePBRSettings.VertexAOStrength);
		emitVertexColor = Color::LinearSRGBToWorking(emitVertexColor);
		glowColor *= PBRParams1.z;
		directColor += Color::LinearToPBRMaterial(glowColor) * Color::LinearToPBRMaterial(emitVertexColor);
	}

	directColor *= Color::PBRLightingScale;
	directionalAmbientColor *= Color::PBRLightingScale;
	outputAlbedo *= Color::PBRLightingScale;
	totalLighting.specular *= Color::PBRLightingScale;

	float3 outputColor = FogNearColor.w * directColor;
#			if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation)
		outputColor = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
#			endif

	float3 outputNormal = normal;
	float outputRoughness = material.Roughness;
#			if defined(WETNESS_EFFECTS)
	if (pbrDetail)
		WetnessEffects::ApplySurfaceWetnessOutput(wetnessState, outputNormal, outputRoughness);
#			endif
	float3 normalVS = normalize(FrameBuffer::WorldToView(outputNormal, false));
	psout.Diffuse = float4(outputColor, 1);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(normalVS), 1 - outputRoughness, 1);
	psout.Albedo = float4(outputAlbedo, 1);
	psout.Specular = float4(totalLighting.specular + wetnessDirectSpecularColor * Color::PBRLightingScale, 1);
	psout.Reflectance = float4(indirectLobes.specular + wetnessReflectance, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(1.0 - vertexAO, 0, 0, 1);
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
	return psout;
}
#		else
PS_OUTPUT DCLFGrassShade(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;
	DCLFGrassPixelStatics(input);

#			if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#			endif

	// Tested by the vertex stage (DCLFGrassPixelValues).
	bool complex = GRASS_IS_COMPLEX(input);

	const float2 diffuseScale = float2(1.0, complex ? 0.5 : 1.0);
	const float2 diffuseUV = float2(input.TexCoord.x, input.TexCoord.y * diffuseScale.y);
#			if defined(DCLF_TEX_FEEDBACK)
	DCLFGrassFeedback(input, diffuseUV, diffuseScale, uint2(input.HPosition.xy));
#			endif
	float4 baseColor = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, diffuseUV, diffuseScale);

	baseColor.xyz = Color::Albedo(ColorManagement::DiffuseToWorking(baseColor.xyz));

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	const bool fullShading = IsFullShading(input);
	// Distant shading still needs the atlas's diffuse half.
	const bool complexDetail = complex && fullShading;
	float4 specColor = complexDetail ? GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, float2(input.TexCoord.x, 0.5 + input.TexCoord.y * 0.5), float2(1.0, 0.5)) : 1;

	psout.MotionVectors = MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1));

	float3 viewDirection = -normalize(input.WorldPosition.xyz);
	float3 vertexNormal = normalize(input.VertexNormal.xyz);

	float viewDepth = dot(FrameBuffer::CameraView[2], float4(input.WorldPosition.xyz, 1.0));
	float2 screenUV = input.HPosition.xy * SharedData::BufferDim.zw;
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);

	float3 clumpNormal = normalize(input.ClumpNormal);
#			if defined(SCREEN_SPACE_SHADOWS)
	float3 faceNormal = GRASS_FACE_NORMAL(input.WorldPosition.xyz, viewDirection, vertexNormal);
#			endif
	const bool sphereNormal = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSphereNormal) != 0;
	const bool useClumpOcclusion = !sphereNormal && !complex;
	// Winding keeps sidedness constant across interpolated blade normals.
	if (!sphereNormal && !frontFace)
		vertexNormal = -vertexNormal;

	float3 normal = vertexNormal;
	float3x3 tbn = 0;

	if (complexDetail) {
		float3 normalColor = GrassLighting::TransformNormal(specColor.xyz);
		// Reconstruct the tangent basis from derivatives because no tangents are supplied.
		tbn = GRASS_TBN(normal, input.WorldPosition.xyz, input.TexCoord.xy);
		normal = normalize(mul(normalColor, tbn));
	}

	// Blend clump shading after constructing the normal-map basis.
	if (!sphereNormal) {
		normal = GrassLighting::GetClumpBlendedNormal(normal, clumpNormal);
	}
	float3 specularNormal = normal;
	if (!sphereNormal)
		specularNormal = PBR::GetThinSurfaceNormal(normal, viewDirection);

	if (!complex || SharedData::grassLightingSettings.OverrideComplexGrassSettings)
		baseColor.xyz *= SharedData::grassLightingSettings.BasicGrassBrightness;

	baseColor.xyz *= GRASS_LOD_BRIGHTNESS(input);

	float roughness = saturate(1.0 - specColor.w);

	const bool hasSubsurface = SharedData::grassLightingSettings.SubsurfaceScatteringAmount > 0.0;
	const float grassOpacity = 1.0 - 0.5 * saturate(SharedData::grassLightingSettings.SubsurfaceScatteringAmount);

	float3 vertexColor = ColorManagement::SRGBToWorking(input.Color.xyz);
	float vertexAO = ColorManagement::SRGBToWorking(max(max(input.Color.r, input.Color.g), input.Color.b));
	vertexColor /= max(vertexAO, EPSILON_DIVISION);

#			if defined(WATER_EFFECTS) || defined(WETNESS_EFFECTS)
	float4 waterData = SharedData::GetWaterData(input.WorldPosition.xyz);
#			endif

#			if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz;
	float skylightingFade = Skylighting::GetFadeOutFactor(input.WorldPosition.xyz);
	sh2 skylightingSH = input.SkylightingSH;
#				if defined(SKYLIGHTING_SHADOW_VIS)
	skylightingShadowVisibility = input.DirLightAndSkyVis.w;
#				endif
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal, vertexAO, skylightingFade);
	if (complex && hasSubsurface)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, grassOpacity);
#			endif  // SKYLIGHTING

#			if defined(WETNESS_EFFECTS)
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewDepth);
	float waterHeight = waterData.w;
	float3 wetnessWorldPosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
#				if defined(SKYLIGHTING)
	float wetnessOcclusion = saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1)));
#				else
	float wetnessOcclusion = 1.0;
#				endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessWorldPosition, wetnessWorldPosition, normal, vertexNormal, waterHeight, wetnessOcclusion, nearFactor, GetGrassRainWetness(vertexNormal, fullShading), 0.0, false, false, (WetnessEffects::WallRainState)0);
	float wetnessPorosity = 1.0;
	WetnessEffects::ApplySurfaceWetnessAlbedo(baseColor.xyz, wetnessState, wetnessPorosity);
#			endif

	float3 dirLightColor = input.DirLightAndSkyVis.xyz;

	float dirNdotL = dot(normal, SharedData::DirLightDirection.xyz);
	const float2 lightDisk = fullShading ? LightDisk::DirectionalSource() : float2(0.0, 1.0);

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

#			if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(waterData, input.WorldPosition.xyz, input.HPosition.xy);
#			endif

	float dirShadow = SharedData::InInterior ? 1.0 : shadowColor.x;
	float dirFrontContactShadow = 1.0;
	float2 dirTransmissionShadow = dirShadow;

#			if defined(SCREEN_SPACE_SHADOWS)
	if (!SharedData::InInterior && fullShading)
		dirFrontContactShadow = ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise,
			dot(faceNormal, SharedData::DirLightDirection.xyz));
#			endif  // SCREEN_SPACE_SHADOWS

	float3 diffuseColor = 0;
	float3 specularColor = 0;

	float3 lightsDiffuseColor = 0;
	float3 lightsSpecularColor = 0;
#			if defined(WETNESS_EFFECTS)
	float3 wetnessDirectSpecularColor = 0;
#			endif

#			if defined(SKYLIGHTING)
	dirTransmissionShadow = SharedData::InInterior ? 1.0 : skylightingShadowVisibility;
#			endif  // SKYLIGHTING

	// Receiver opacity cannot determine whether the object blocking sunlight transmits it.
	dirTransmissionShadow = min(dirTransmissionShadow, dirShadow);

	float canopyVisibility = GrassLighting::GetCanopyVisibility(input.VertexNormal.w);
	float dirClumpVisibility = canopyVisibility * (useClumpOcclusion ? GrassLighting::GetClumpLightVisibility(clumpNormal, SharedData::DirLightDirection.xyz) : 1.0);
	float dirDetailedShadow = ColorManagement::SceneColor::ScaleByLinear(dirShadow * dirFrontContactShadow, dirClumpVisibility);
	dirTransmissionShadow.x = ColorManagement::SceneColor::ScaleByLinear(dirTransmissionShadow.x * dirFrontContactShadow, dirClumpVisibility);
	dirTransmissionShadow.y = ColorManagement::SceneColor::ScaleByLinear(dirTransmissionShadow.y, dirClumpVisibility);

	float3 albedo = baseColor.xyz * vertexColor;
	float3 reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo;
	GrassLighting::GetSubsurfaceAlbedos(albedo, SharedData::grassLightingSettings.SubsurfaceScatteringAmount,
		SharedData::grassLightingSettings.SubsurfaceBalance, reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo);
	// Basic grass uses its split albedo as the full scattering budget.
	float3 shineThroughAlbedo = complex && hasSubsurface ? albedo : 0.0;
	float3 transmissionRadiance;
	PBR::GetThinSurfaceDirectScattering(reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo, shineThroughAlbedo, grassOpacity, dirLightColor * Color::BRDFScale,
		dirNdotL, 0.0, dirDetailedShadow, dirTransmissionShadow, lightsDiffuseColor, transmissionRadiance, lightDisk);

	float3 dirDiffuseColor = lightsDiffuseColor;
	float3 dirSpecularColor = 0;
	if (complexDetail)
		dirSpecularColor = dirDetailedShadow * GrassLighting::GetLightSpecularInput(SharedData::DirLightDirection.xyz, viewDirection, specularNormal, dirLightColor, SharedData::grassLightingSettings.Glossiness, lightDisk) * Color::BRDFScale;
#			if defined(WETNESS_EFFECTS)
	if (fullShading)
		transmissionRadiance *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow * Color::PBRLightingCompensation * Color::PBRLightingScale, dirDiffuseColor, dirSpecularColor, wetnessDirectSpecularColor, lightDisk);
#			endif
	lightsDiffuseColor = dirDiffuseColor;
	lightsSpecularColor += dirSpecularColor;

#			if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewDepth, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;

			[loop] for (uint i = 0; i < lightCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
				LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];

				float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
				float distSq = dot(lightDirection, lightDirection);
				if (!(light.lightFlags & LightLimitFix::LightFlags::Lightning) && distSq >= light.radius * light.radius)
					continue;
				float lightDist = sqrt(distSq);

				float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
				if (intensityMultiplier < 1e-5)
					continue;

				float3 lightColor = Color::PointLight(light.color.xyz) * intensityMultiplier * light.fade;
				float lightShadow = 1.0;

				float shadowComponent = 1.0;
				[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
				{
					shadowComponent = GetGrassLocalShadow(light, input.WorldPosition.xyz, screenNoise, fullShading);
					lightShadow *= shadowComponent;
				}
				else if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
				{
					shadowComponent = shadowColor[light.shadowLightIndex];
					lightShadow *= shadowComponent;
				}

				float3 normalizedLightDirection = lightDirection / max(lightDist, EPSILON_DIVISION);

				float3 pointLightColor = lightColor;
				lightShadow = ColorManagement::SceneColor::ScaleByLinear(lightShadow, canopyVisibility * (useClumpOcclusion ? GrassLighting::GetClumpLightVisibility(clumpNormal, normalizedLightDirection) : 1.0));
				lightColor *= lightShadow;

				float NdotL = dot(normal, normalizedLightDirection);
				float3 lightDiffuseColor, lightTransmissionColor;
				PBR::GetThinSurfaceDirectScattering(reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo, shineThroughAlbedo, grassOpacity, lightColor * Color::BRDFScale,
					NdotL, 0.0, 1.0, 1.0, lightDiffuseColor, lightTransmissionColor);
				float3 lightSpecularColor = 0;

				if (complexDetail)
					lightSpecularColor = GrassLighting::GetLightSpecularInput(normalizedLightDirection, viewDirection, specularNormal, lightColor, SharedData::grassLightingSettings.Glossiness) * Color::BRDFScale;
#				if defined(WETNESS_EFFECTS)
				if (fullShading)
					lightTransmissionColor *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, normalizedLightDirection, pointLightColor, lightShadow * Color::PBRLightingCompensation * Color::PBRLightingScale, lightDiffuseColor, lightSpecularColor, wetnessDirectSpecularColor);
#				endif
				transmissionRadiance += lightTransmissionColor;
				lightsDiffuseColor += lightDiffuseColor;
				lightsSpecularColor += lightSpecularColor;
			}
		}
	}
#			endif  // LIGHT_LIMIT_FIX

	diffuseColor += lightsDiffuseColor;

	float3 frontAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));
#			if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		frontAmbientColor = ImageBasedLighting::GetDiffuseIBL(frontAmbientColor, -normal, input.WorldPosition.xyz);
#			endif

	float3 reflectance = 0;
	float3 diffuseLobeWeight = reflectionAlbedo;
#			if defined(WETNESS_EFFECTS)
	float3 wetnessReflectance = 0;
	if (fullShading)
		wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(diffuseLobeWeight, reflectance, wetnessState, viewDirection);
	frontTransmissionAlbedo *= 1.0 - wetnessReflectance;
	backTransmissionAlbedo *= 1.0 - wetnessReflectance;
#			endif

	float3 directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(frontAmbientColor * diffuseLobeWeight, canopyVisibility);
	diffuseColor += directionalAmbientColor;

#			if defined(SKYLIGHTING)
	Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, diffuseLobeWeight, skylightingDiffuse);
#			endif

	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionAlbedo = ColorManagement::SceneColor::ScaleByLinear(side == 0 ? frontTransmissionAlbedo : backTransmissionAlbedo, canopyVisibility);
		[branch] if (any(transmissionAlbedo > 0.0))
		{
			float3 transmissionNormal = side == 0 ? normal : -normal;
			float3 ambientColor = frontAmbientColor;
			if (side == 1) {
				ambientColor = Color::Ambient(max(0, SharedData::GetAmbient(transmissionNormal)));
#			if defined(IBL)
				if (SharedData::iblSettings.EnableIBL)
					ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, -transmissionNormal, input.WorldPosition.xyz);
#			endif
			}
			float3 transmittedAmbientColor = GetThinSurfaceTransmissionLighting(ambientColor, transmissionAlbedo, transmissionNormal,
				input.WorldPosition.xyz, vertexAO, complex ? grassOpacity : 1.0
#			if defined(SKYLIGHTING)
				,
				skylightingSH,
				skylightingFade
#			endif
			);
			if (side == 1)
				transmittedAmbientColor = PBR::GetThinSurfaceBackAmbient(directionalAmbientColor, transmittedAmbientColor);
			diffuseColor += transmittedAmbientColor;
			directionalAmbientColor += transmittedAmbientColor;
		}
	}

	diffuseColor += transmissionRadiance;

	specularColor += lightsSpecularColor;
	specularColor *= specColor.w * SharedData::grassLightingSettings.SpecularStrength;
#			if defined(WETNESS_EFFECTS)
	specularColor += wetnessDirectSpecularColor;
#			endif

	psout.Diffuse.xyz = FogNearColor.w * diffuseColor;
#			if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation)
		psout.Diffuse.xyz = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
#			endif

	float3 outputNormal = normal;
	float outputRoughness = roughness;
#			if defined(WETNESS_EFFECTS)
	if (fullShading)
		WetnessEffects::ApplySurfaceWetnessOutput(wetnessState, outputNormal, outputRoughness);
#			endif
	float3 normalVS = normalize(FrameBuffer::WorldToView(outputNormal, false));
#			if defined(WETNESS_EFFECTS)
	psout.Reflectance = float4(reflectance + wetnessReflectance, 1);
#			else
	psout.Reflectance = float4(reflectance, 1);
#			endif
	psout.Albedo = float4(diffuseLobeWeight, 1);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(normalVS), 1.0 - outputRoughness, 1);

	psout.Specular = float4(specularColor, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(1.0 - vertexAO, 0, 0, 0);
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
	return psout;
}
#		endif  // TRUE_PBR
#	else
PS_OUTPUT DCLFGrassShade(PS_INPUT input)
{
	PS_OUTPUT psout;
	DCLFGrassPixelStatics(input);
#		if defined(DCLF_TEX_FEEDBACK)
	DCLFGrassFeedback(input, input.TexCoord.xy, 1.0, uint2(input.HPosition.xy));
#		endif

#		if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#		endif

	float4 baseColor = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, input.TexCoord.xy, 1.0);

	baseColor.xyz = Color::Albedo(ColorManagement::DiffuseToWorking(baseColor.xyz));

	baseColor.xyz *= GRASS_LOD_BRIGHTNESS(input);

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	float viewDepth = dot(FrameBuffer::CameraView[2], float4(input.WorldPosition.xyz, 1.0));
	float2 screenUV = input.HPosition.xy * SharedData::BufferDim.zw;
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

	float3 dirLightColor = input.DirLightAndSkyVis.xyz;
#		if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(SharedData::GetWaterData(input.WorldPosition.xyz), input.WorldPosition.xyz, input.HPosition.xy);
#		endif

	const bool fullShading = IsFullShading(input);
	float dirDetailedShadow = 1.0;

	if (!SharedData::InInterior)
		dirDetailedShadow = shadowColor.x;

#		if defined(SCREEN_SPACE_SHADOWS)
	if (!SharedData::InInterior && fullShading)
		dirDetailedShadow *= ScreenSpaceShadows::GetScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise);
#		endif  // SCREEN_SPACE_SHADOWS

	const float2 lightDisk = fullShading ? LightDisk::DirectionalSource() : float2(0.0, 1.0);
	float3 diffuseColor = dirLightColor * dirDetailedShadow * LightDisk::DiffuseCosine(input.DirLightAngle, lightDisk);

#		if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewDepth, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;

			[loop] for (uint i = 0; i < lightCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
				LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];

				float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
				float distSq = dot(lightDirection, lightDirection);
				if (!(light.lightFlags & LightLimitFix::LightFlags::Lightning) && distSq >= light.radius * light.radius)
					continue;
				float lightDist = sqrt(distSq);

				float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
				if (intensityMultiplier < 1e-5)
					continue;

				float3 lightColor = Color::PointLight(light.color.xyz) * intensityMultiplier * light.fade;

				float lightShadow = 1.0;

				float shadowComponent = 1.0;
				[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
				{
					shadowComponent = GetGrassLocalShadow(light, input.WorldPosition.xyz, screenNoise, fullShading);
					lightShadow *= shadowComponent;
				}
				else if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
				{
					shadowComponent = shadowColor[light.shadowLightIndex];
					lightShadow *= shadowComponent;
				}

				lightColor *= lightShadow;

				diffuseColor += lightColor;
			}
		}
	}
#		endif  // LIGHT_LIMIT_FIX

	float3 ddx = mul((float3x3)FrameBuffer::CameraView, DCLFGrassPositionDdx);
	float3 ddy = mul((float3x3)FrameBuffer::CameraView, DCLFGrassPositionDdy);
	float3 normalVS = -normalize(cross(ddx, ddy));
	float3 normal = normalize(FrameBuffer::ViewToWorld(normalVS, false));

	float3 vertexColor = ColorManagement::SRGBToWorking(input.Color.xyz);

#		if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz;
	sh2 skylightingSH = input.SkylightingSH;
#			if defined(SKYLIGHTING_SHADOW_VIS)
	skylightingShadowVisibility = input.DirLightAndSkyVis.w;
#			endif
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal);
#		endif  // SKYLIGHTING

	float3 directionalAmbientColor = Color::Ambient(max(0, AmbientColor.xyz));

#		if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal, input.WorldPosition.xyz);
#		endif

	float3 albedo = baseColor.xyz * vertexColor;

	diffuseColor = diffuseColor * Color::BRDFScale + directionalAmbientColor;

	diffuseColor *= albedo;
	directionalAmbientColor *= albedo;

#		if defined(SKYLIGHTING)
	Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, albedo, skylightingDiffuse);
#		endif

	psout.Diffuse.xyz = FogNearColor.w * diffuseColor;

	psout.Diffuse.w = 1;

	psout.MotionVectors = MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1));
	psout.Normal.xy = GBuffer::EncodeNormal(normalVS);
	psout.Normal.zw = 0;

	psout.Albedo = float4(albedo, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(0, 0, 0, 0);

	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
	return psout;
}
#	endif

#	if !defined(RENDER_DEPTH)
// The perspective-correct weights of the triangle's vertices at a pixel: the homogeneous edge functions, which need no near-plane clipping.
float3 DCLFGrassEdges(float4 a_clip[3], float2 a_pixel)
{
	const float2 ndc = float2(a_pixel.x * DCLFGrassViewportRcp.x * 2.0 - 1.0, 1.0 - a_pixel.y * DCLFGrassViewportRcp.y * 2.0);
	// Relative to the pixel, so that a small triangle's cross products keep their precision.
	const float2 v0 = a_clip[0].xy - ndc * a_clip[0].w, v1 = a_clip[1].xy - ndc * a_clip[1].w, v2 = a_clip[2].xy - ndc * a_clip[2].w;
	return float3(v1.x * v2.y - v1.y * v2.x, v2.x * v0.y - v2.y * v0.x, v0.x * v1.y - v0.y * v1.x);
}
float3 DCLFGrassWeights(float3 a_edges)
{
	const float sum = a_edges.x + a_edges.y + a_edges.z;
	return a_edges / (sum == 0.0 ? 1.0 : sum);
}

// The sun's attenuation and the skylighting at the middle of the instance's canopy, so the whole clump is lit alike. GrassLightingCS did it
// for the instances its table has room for.
void DCLFGrassLighting(uint a_index, VS_INPUT a_instance, float3 a_origin, uint a_tier, inout PS_INPUT a_input)
{
	const uint number = DeviceLoad(InstanceFrame, DeviceRefAdd(DCLFGrassDraw().frame, sizeof(InstanceFrame) * a_index)).light;
	[branch] if (number < kLitInstances)
	{
		const InstanceLight light = DeviceLoad(InstanceLight, DeviceRefAdd(DCLFGrassDraw().light, 4 * kLitInstances + sizeof(InstanceLight) * number));
		a_input.DirLightAndSkyVis = float4(light.sunAttenuation * GetGrassSunColor(), light.sunVisibility);
#		if defined(SKYLIGHTING)
		a_input.SkylightingSH = light.skylighting;
#		endif
		return;
	}
	const float3 up = float3(a_instance.InstanceData2.z, a_instance.InstanceData3.zw);
	const float canopyHeight = asfloat(DCLFGrassTierWord(kBucketCanopyHeight, a_tier));
	const float3 base = (a_origin - FrameBuffer::CameraPosAdjust.xyz) + a_instance.InstanceData1.xyz;
	const float3 canopy = GrassInstance::GetCanopyMiddle(base, up, canopyHeight, a_instance.InstanceData4.y);
	a_input.DirLightAndSkyVis = float4(GetGrassSunColor() * GrassInstance::GetSunAttenuation(canopy, FrameBuffer::CameraPosAdjust.xyz, LinearSampler), 1.0);
#		if defined(SKYLIGHTING)
	float shadowVisibility;
	a_input.SkylightingSH = GrassInstance::SampleSkylighting(canopy, normalize(up), shadowVisibility, !IsFullShading(a_input));
	a_input.DirLightAndSkyVis.w = shadowVisibility;
#		endif
}

#		define GRASS_INTERPOLATE(a_member, a_weights) (corner[0].a_member + (a_weights).y * (corner[1].a_member - corner[0].a_member) + (a_weights).z * (corner[2].a_member - corner[0].a_member))

PS_OUTPUT main(float4 a_position : SV_Position)
{
	const int3 pixel = int3(a_position.xy, 0);
	Texture2D<uint2> ids = ResourceDescriptorHeap[DCLFGrassIds];
	const uint2 id = ids.Load(pixel);
	// Skips empty pixels and foliage, whose IDs have bit 31 (SceneRenderer/FoliageVisibility.hlsli).
	[branch] if (id.x - 1 >= 0x7FFFFFFFu)
	{
		discard;
		return (PS_OUTPUT)0;
	}
	const uint index = id.x - 1;
	const DCLFGrassInstance instance = DCLFGrassInstanceAt(index);
	const uint bucket = instance.shape.bucket;
	const uint flags = DeviceLoad(BucketRow, DeviceRefAdd(DCLFGrassDraw().buckets, bucket * sizeof(BucketEntry))).flags;
	// Each program shades its own buckets.
	[branch] if (((flags & kBucketTruePbr) != 0) != (DCLFGrassProgram != 0))
	{
		discard;
		return (PS_OUTPUT)0;
	}
	DCLFGrassStatics(bucket);
	const MeshRow mesh = DCLFGrassMesh(DCLFGrassTierWord(kBucketMesh, instance.frame.w & kFrameTierMask));
	// The triangle's three R16 indices, in the two words that hold them.
	const DCLFGrassLeads leads = DCLFGrassLeadsOf(mesh);
	const uint firstIndex = mesh.firstIndex + 3 * (DCLFGrassLeadWord(leads, id.y) & 0xFFFFu);
	const uint2 words = DeviceLoad(uint2, DeviceRefAdd(DCLFGrassDraw().indexArena, (firstIndex >> 1) * 4), 4);
	const uint3 corners = (firstIndex & 1) != 0 ? uint3(words.x >> 16, words.y & 0xFFFFu, words.y >> 16) : uint3(words.x & 0xFFFFu, words.x >> 16, words.y & 0xFFFFu);

	VS_INPUT vertexInput;
	DCLFGrassInstanceData(index, vertexInput);
	VS_OUTPUT corner[3];
	float4 clip[3];
	[unroll] for (uint c = 0; c < 3; ++c)
	{
		DCLFGrassMeshVertex(mesh, DCLFGrassVertexOf(leads, corners[c]), vertexInput);
		corner[c] = DCLFGrassVertex(vertexInput, instance.shape.origin, instance.frame, bucket);
		clip[c] = corner[c].HPosition;
	}

	const float3 edges = DCLFGrassEdges(clip, a_position.xy);
	const float3 weights = DCLFGrassWeights(edges);
	// The differences from the quad's top left pixel, as a 2x2 quad of the triangle's own draw would have them.
	const float2 quad = float2(pixel.xy & ~1) + 0.5;
	const float3 weights00 = DCLFGrassWeights(DCLFGrassEdges(clip, quad));
	const float3 weights10 = DCLFGrassWeights(DCLFGrassEdges(clip, quad + float2(1, 0)));
	const float3 weights01 = DCLFGrassWeights(DCLFGrassEdges(clip, quad + float2(0, 1)));

	// The ID is stale when something drew over the grass later: the triangle's depth is then not the pixel's. The rasterizer snaps vertices to
	// 1/256 of a pixel. The test allows 1/16 and a few steps of the depth format, and the pixel's owner draws over what it lets through.
	Texture2D<float> depthTexture = ResourceDescriptorHeap[DCLFGrassDepth];
	const float depth = depthTexture.Load(pixel);
	const float3 clipZ = float3(clip[0].z, clip[1].z, clip[2].z), clipW = float3(clip[0].w, clip[1].w, clip[2].w);
	const float depth00 = dot(weights00, clipZ) / dot(weights00, clipW);
	const float slope = abs(dot(weights10, clipZ) / dot(weights10, clipW) - depth00) + abs(dot(weights01, clipZ) / dot(weights01, clipW) - depth00);
	const float ownDepth = lerp(DCLFGrassDepthRange.x, DCLFGrassDepthRange.y, dot(weights, clipZ) / dot(weights, clipW));
	[branch] if (abs(ownDepth - depth) > slope / 16.0 + 1e-6)
	{
		discard;
		return (PS_OUTPUT)0;
	}

	PS_INPUT input = corner[0];
	input.HPosition = float4(a_position.xy, depth, dot(weights, clipW));
	input.TexCoord = GRASS_INTERPOLATE(TexCoord, weights);
	input.Color = GRASS_INTERPOLATE(Color, weights);
	input.WorldPosition = GRASS_INTERPOLATE(WorldPosition, weights);
	input.PreviousWorldPosition = GRASS_INTERPOLATE(PreviousWorldPosition, weights);
#		ifdef GRASS_LIGHTING
	input.VertexNormal = GRASS_INTERPOLATE(VertexNormal, weights);
	input.ClumpNormal = GRASS_INTERPOLATE(ClumpNormal, weights);
#		else
	input.DirLightAngle = GRASS_INTERPOLATE(DirLightAngle, weights);
#		endif
	input.Bucket |= DCLFGrassPixelValues(instance.frame.w & kFrameTierMask).w ? kDCLFGrassPackedComplex : 0u;
	DCLFGrassLighting(index, vertexInput, instance.shape.origin, instance.frame.w & kFrameTierMask, input);

	const float3 weightsDdx = weights10 - weights00, weightsDdy = weights01 - weights00;
	DCLFGrassUvDdx = weightsDdx.y * (corner[1].TexCoord - corner[0].TexCoord) + weightsDdx.z * (corner[2].TexCoord - corner[0].TexCoord);
	DCLFGrassUvDdy = weightsDdy.y * (corner[1].TexCoord - corner[0].TexCoord) + weightsDdy.z * (corner[2].TexCoord - corner[0].TexCoord);
	DCLFGrassPositionDdx = weightsDdx.y * (corner[1].WorldPosition - corner[0].WorldPosition) + weightsDdx.z * (corner[2].WorldPosition - corner[0].WorldPosition);
	DCLFGrassPositionDdy = weightsDdy.y * (corner[1].WorldPosition - corner[0].WorldPosition) + weightsDdy.z * (corner[2].WorldPosition - corner[0].WorldPosition);
	DCLFGrassMipScale = exp2(SharedData::MipBias);
	DCLFGrassBiasedUvDdx = DCLFGrassUvDdx * DCLFGrassMipScale;
	DCLFGrassBiasedUvDdy = DCLFGrassUvDdy * DCLFGrassMipScale;
#		ifdef GRASS_LIGHTING
	return DCLFGrassShade(input, (dot(edges, clipW) > 0.0) == (DCLFGrassFrontCCW != 0));
#		else
	return DCLFGrassShade(input);
#		endif
}
#	endif  // !RENDER_DEPTH

#endif  // PSHADER
