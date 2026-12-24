// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

#if defined(DCLF_PULLED)
// Drawcall Limit Fix's grass (Features/Grass/GrassLayout.h), a visibility buffer. The Z-prepass (the RENDER_DEPTH build, DCLF_GRASS_IDS)
// draws grass once and writes each pixel's instance and triangle with its depth. A fullscreen draw per colour program (the colour builds,
// DCLF_GRASS_RESOLVE) then shades the pixels from them: its pixel stage runs the vertex stage's code for the triangle's three vertices.
// The Z-prepass's draws are a multi-draw a phase, whose count and arguments the cull wrote, one indexed instanced draw a bucket's tier,
// whose instances (firstInstance on) are the visible list's entries. The indices come from grass's index arena, and the draw's base vertex
// carries its draw slot. Both stages fetch the instance, its shape's origin, its bucket's row, its mesh's vertex and the cull's
// InstanceFrame (wind, fade, flags) through the buffer view refs in the draw row, and the textures from the descriptor heap. They bind
// nothing a draw would vary: the engine's per-pass PerGeometry, PerMaterial, alpha reference and permutation blocks become statics set from the rows
// (DCLFGrassStatics), Grass Collision's texture and block come from the draw row (GRASS_COLLISION_EXTERNAL), and Grass
// Optimizations' instance buffer is replaced by the cull's (its path is not taken: the instances are DCLF's).
// The permutation block's values become assignable statics (Permutation.hlsli).
#	define DCLF_PULLED_ROWS
#	undef GRASS_OPTIMIZATIONS
#	define GRASS_COLLISION_EXTERNAL
// No object rows: a family's push data is its own (below), not DCLFObjects.hlsli's, which Light Limit Fix's header would include.
#	undef DCLF_BINDLESS
#	undef DCLF_BINDLESS_DRAW
#	if defined(RENDER_DEPTH)
#		define DCLF_GRASS_IDS
// This stage tests depth after its alpha test, so it would report fragments that end up hidden.
#		undef DCLF_TEX_FEEDBACK
#	else
#		define DCLF_GRASS_RESOLVE
#	endif
// The draw's push data (DrawPipelines.h, kDrawPushBinding): the draw row's buffer view ref, the pass's phase and the colour program (0 base,
// 1 TruePBR). The phase needs no reading: a phase-two draw's firstInstance already starts past phase one's instances.
cbuffer DCLFGrassPush : register(b190)
{
	uint2 DCLFGrassDrawAddress : packoffset(c0.x);
	uint DCLFGrassPhase : packoffset(c0.z);
	uint DCLFGrassProgram : packoffset(c0.w);
#	if defined(DCLF_GRASS_RESOLVE)
	uint DCLFGrassIds : packoffset(c1.x);
	uint DCLFGrassDepth : packoffset(c1.y);
	uint2 DCLFGrassDraws : packoffset(c1.z);
	float2 DCLFGrassViewportRcp : packoffset(c2.x);
	float2 DCLFGrassDepthRange : packoffset(c2.z);
	uint DCLFGrassFrontCCW : packoffset(c3.x);
#	endif
#	if !defined(__spirv__) && !defined(DCLF_START_INSTANCE)
	// D3D12: SV_InstanceID does not count the draw's first instance. The family's signature writes it into this word per draw instead
	// (DrawPipelines.h, kDrawPushInstance; GrassArgsCS stores it before the draw's arguments). With Shader Model 6.8 the stage adds
	// SV_StartInstanceLocation instead (DCLF_START_INSTANCE).
	uint DCLFGrassInstanceWord : packoffset(c5.w);
#	endif
};
#	if defined(DCLF_GRASS_RESOLVE)
// Neighbouring pixels of the resolve read different meshes' buffers. The tables' refs stay uniform.
#		include "Common/DeviceRef.hlsli"
ByteAddressBuffer DCLFGrassMeshBuffer(DeviceRef a_ref)
{
	return ResourceDescriptorHeap[NonUniformResourceIndex(a_ref.x)];
}
#		define DCLFStreamLoad(T, a_ref) DCLFGrassMeshBuffer(a_ref).Load<T>((a_ref).y)
#	endif
#	include "Common/DCLFVertexPull.hlsli"
DeviceRef DCLFGrassDraw() { return DCLFGrassDrawAddress; }
// GrassInstances::DrawRow: the tables' refs, then the frame's values.
DeviceRef DCLFGrassTable(uint a_offset) { return DeviceLoad(uint2, DeviceRefAdd(DCLFGrassDraw(), a_offset), 8); }
uint DCLFGrassDrawUint(uint a_offset) { return DeviceLoad(uint, DeviceRefAdd(DCLFGrassDraw(), a_offset), 4); }
float4 DCLFGrassDrawFloat4(uint a_offset) { return asfloat(DeviceLoad(uint4, DeviceRefAdd(DCLFGrassDraw(), a_offset), 4)); }
static const uint kDCLFGrassInstances = 0, kDCLFGrassShapes = 8, kDCLFGrassBuckets = 16, kDCLFGrassMeshes = 24, kDCLFGrassOwners = 32,
				  kDCLFGrassFrame = 40, kDCLFGrassVisible = 48;
static const uint kDCLFGrassWindVector = 64, kDCLFGrassTimeBase = 80, kDCLFGrassDirLightDirection = 96, kDCLFGrassDirLightColor = 112,
				  kDCLFGrassAmbientColor = 128, kDCLFGrassShadowMaskIndex = 144, kDCLFGrassCollisionIndex = 148, kDCLFGrassCollisionPerFrame = 160,
				  kDCLFGrassFeedback = 240, kDCLFGrassIndexArena = 248;
// CullRow (at 256): AlphaParam1 and AlphaParam2 are its alphaParam1, alphaParam2 (words 9 and 10).
static const uint kDCLFGrassAlphaParams = 256 + 36;
// GrassInstances::BucketRow (224 bytes): mesh[3] by tier, flags, ..., diffuse, depth sampler, colour sampler, alpha reference at 32;
// wavePeriod at 64, pbrFlags at 76, scaleMask at 80, layoutTexel at 92, normal, RMAOS, features textures and the PBR sampler at 96, pbrParams1 and 2,
// windDirection at 144, pbrParams3 and 4 at 160, fuzz and emissive textures at 192, canopyHeight[3] by tier at 200.
static const uint kDCLFGrassBucketStride = 224, kDCLFGrassBucketFlags = 12, kDCLFGrassBucketTextures = 32, kDCLFGrassBucketWavePeriod = 64,
				  kDCLFGrassBucketPbrFlags = 76, kDCLFGrassBucketScaleMask = 80, kDCLFGrassBucketLayoutTexel = 92, kDCLFGrassBucketPbrTextures = 96, kDCLFGrassBucketPbrParams1 = 112,
				  kDCLFGrassBucketPbrParams2 = 128, kDCLFGrassBucketWindDirection = 144, kDCLFGrassBucketPbrParams3 = 160,
				  kDCLFGrassBucketPbrParams4 = 176, kDCLFGrassBucketFuzzEmissive = 192, kDCLFGrassBucketCanopyHeight = 200,
				  kDCLFGrassBucketFuzzRoughness = 212;
static const uint kDCLFGrassBucketTruePbr = 1u << 0, kDCLFGrassBucketSphereNormal = 1u << 1;
// GrassInstances::InstanceFrame (8 bytes): windCur and windPrev as halfs; the fade (unorm16) and, in the high 16 bits, the flags (bits 0-1 the
// tier, 2 in collision range, 3 simple shading). The vertex stage takes it unpacked (DCLFGrassFrame: windCur, windPrev, fade as floats, flags).
static const uint kDCLFGrassFrameStride = 8, kDCLFGrassTierMask = 3u, kDCLFGrassInCollisionRange = 1u << 2, kDCLFGrassSimpleShading = 1u << 3;
static const uint kDCLFGrassNone = 0xFFFFFFFFu;
// GrassInstances::MeshRow (48 bytes): vertex ref, index ref, vertex layout, index count, vertex stride, first index.
static const uint kDCLFGrassMeshStride = 48, kDCLFGrassTiers = 3;
#endif

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/GrassInstance.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#define DEFERRED

#if defined(GRASS_OPTIMIZATIONS) || defined(DCLF_PULLED)
// The instances carry a LOD tier and a far (simple shading) flag, and no WorldView: culled by Grass Optimizations' or by Drawcall
// Limit Fix's compute.
#	define GRASS_CULLED_INSTANCES
#endif

#ifdef GRASS_LIGHTING
#	define GRASS
#endif  // GRASS_LIGHTING

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if defined(VSHADER) || defined(DCLF_GRASS_RESOLVE)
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
#	if !defined(GRASS_OPTIMIZATIONS) && !defined(DCLF_PULLED)
	float2 Depth: TEXCOORD4;
#	endif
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
#		ifndef GRASS_CULLED_INSTANCES
	// Preserve the engine's WorldView transform for standard-path geometric normals.
	float3 ViewSpacePosition: TEXCOORD3;
#		endif
#	endif
#endif
#if defined(GRASS_OPTIMIZATIONS) && !defined(DCLF_PULLED)
	nointerpolation float IsComplex: TEXCOORD8;
#endif
#if defined(GRASS_CULLED_INSTANCES) && !defined(RENDER_DEPTH) && !defined(DCLF_PULLED)
	nointerpolation float IsFar: TEXCOORD9;
	// 0 = full mesh, 1 = middle LOD mesh, 2 = far LOD mesh.
	nointerpolation float LodTier: TEXCOORD10;
#endif
#if defined(DCLF_GRASS_IDS)
	// The bucket's diffuse, the pass's sampler (15 bits) with a complex diffuse's bit and the vertex's lead (16 bits) above it, the alpha
	// reference, and the instance slot + 1. A flat value is its triangle's leading vertex's on both APIs, so the lead names the triangle.
	nointerpolation uint4 BucketPixel: TEXCOORD12;
#elif defined(DCLF_PULLED)
	// The instance's bucket, whose row the resolve reads its textures and samplers from, with the kDCLFGrassPacked* bits above it.
	nointerpolation uint Bucket: TEXCOORD11;
#endif
};

#if defined(DCLF_GRASS_RESOLVE)
static const uint kDCLFGrassPackedBucketMask = 0xFFFFu;
static const uint kDCLFGrassPackedComplex = 1u << 16;
static const uint kDCLFGrassPackedFar = 1u << 17;
static const uint kDCLFGrassPackedTierShift = 18;
#	define GRASS_IS_FAR(a_input) (((a_input).Bucket & kDCLFGrassPackedFar) ? 1.0 : 0.0)
#	define GRASS_LOD_TIER(a_input) float((a_input).Bucket >> kDCLFGrassPackedTierShift)
#	define GRASS_BUCKET(a_input) ((a_input).Bucket & kDCLFGrassPackedBucketMask)
#	define GRASS_IS_COMPLEX(a_input) (((a_input).Bucket & kDCLFGrassPackedComplex) != 0)
#else
#	define GRASS_IS_FAR(a_input) (a_input).IsFar
#	define GRASS_LOD_TIER(a_input) (a_input).LodTier
#endif

#if defined(DCLF_PULLED)
// PerGeometry's values that DCLF's draws read (none of its transforms: an instance's position is its shape's origin plus its own),
// from the draw row (one for the frame: what SetupGeometry writes per pass) and ScaleMask and WindVector.xy (the shapes' rotation)
// from the bucket's row, set by DCLFGrassStatics first in both stages' main. [UNVERIFIED] which of SetupGeometry's b2 values are per
// frame (GrassLayout.h, DrawRow): read as laid out. WindTimer and PreviousWindTimer are what the cull's InstanceFrame wind was made from (the vertex
// stage reads that, not them).
static float4 FogNearColor;  // only w: the row's dirLightColor.w
static float3 WindVector;
static float WindTimer;
static float3 DirLightDirection;
static float PreviousWindTimer;
static float3 DirLightColor;
static float AlphaParam1;
static float3 AmbientColor;
static float AlphaParam2;
static float3 ScaleMask;
static float ShadowClampValue;

// The bucket's row (GrassInstances::BucketRow), set by DCLFGrassStatics.
static DeviceRef DCLFGrassBucketRow;

void DCLFGrassStatics(uint a_bucket)
{
	DCLFGrassBucketRow = DeviceRefAdd(DCLFGrassTable(kDCLFGrassBuckets), a_bucket * kDCLFGrassBucketStride);
	// The shared wind's direction for all grass when w is set, else the shapes' own.
	const float4 frameWind = DCLFGrassDrawFloat4(kDCLFGrassWindVector);
	WindVector = float3(frameWind.w != 0.0 ? frameWind.xy : asfloat(DeviceLoad(uint2, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketWindDirection), 4)), frameWind.z);
	const float2 timeBase = asfloat(DeviceLoad(uint2, DeviceRefAdd(DCLFGrassDraw(), kDCLFGrassTimeBase), 4));  // timeBase, prevTimeBase
	const float wavePeriod = asfloat(DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketWavePeriod), 4));
	WindTimer = timeBase.x * wavePeriod;
	PreviousWindTimer = timeBase.y * wavePeriod;
	const float4 dirLightDirection = DCLFGrassDrawFloat4(kDCLFGrassDirLightDirection);  // w ShadowClampValue
	DirLightDirection = dirLightDirection.xyz;
	ShadowClampValue = dirLightDirection.w;
	const float4 dirLightColor = DCLFGrassDrawFloat4(kDCLFGrassDirLightColor);  // w FogNearColor.w
	DirLightColor = dirLightColor.xyz;
	FogNearColor = float4(0, 0, 0, dirLightColor.w);
	AmbientColor = DCLFGrassDrawFloat4(kDCLFGrassAmbientColor).xyz;
	const float2 alphaParams = asfloat(DeviceLoad(uint2, DeviceRefAdd(DCLFGrassDraw(), kDCLFGrassAlphaParams), 4));
	AlphaParam1 = alphaParams.x;
	AlphaParam2 = alphaParams.y;
	ScaleMask = asfloat(DeviceLoad(uint3, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketScaleMask), 4));
	// What CS's SetupGeometry hook puts in the permutation block for a sphere-normal property (Hooks.cpp, GrassSphereNormal).
	const uint flags = DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketFlags), 4);
	Permutation::ExtraShaderDescriptor = (flags & kDCLFGrassBucketSphereNormal) ? Permutation::ExtraFlags::GrassSphereNormal : 0;
}
#else
cbuffer PerGeometry : register(b2)
{
	row_major float4x4 WorldViewProj : packoffset(c0);
	row_major float4x4 WorldView : packoffset(c4);
	row_major float4x4 World : packoffset(c8);
	row_major float4x4 PreviousWorld : packoffset(c12);
	float4 FogNearColor : packoffset(c16);
	float3 WindVector : packoffset(c17);
	float WindTimer : packoffset(c17.w);
	float3 DirLightDirection : packoffset(c18);
	float PreviousWindTimer : packoffset(c18.w);
	float3 DirLightColor : packoffset(c19);
	float AlphaParam1 : packoffset(c19.w);
	float3 AmbientColor : packoffset(c20);
	float AlphaParam2 : packoffset(c20.w);
	float3 ScaleMask : packoffset(c21);
	float ShadowClampValue : packoffset(c21.w);
}
#endif  // DCLF_PULLED

#if defined(VSHADER) || defined(DCLF_GRASS_RESOLVE)

#	ifdef GRASS_COLLISION
#		if defined(DCLF_PULLED)
// Grass Collision's texture (GRASS_COLLISION_EXTERNAL): its latest published one, in the descriptor heap at the draw row's index.
Texture2D<float4> GrassCollisionTexture()
{
	Texture2D<float4> t = ResourceDescriptorHeap[DCLFGrassDrawUint(kDCLFGrassCollisionIndex)];
	return t;
}
#		endif
#		define GRASS_COLLISION_REGULAR_GRASS
#		include "GrassCollision\\GrassCollision.hlsli"
#		undef GRASS_COLLISION_REGULAR_GRASS
#		if defined(DCLF_PULLED)
// Grass Collision's GrassCollisionPerFrame block (b5), copied into the draw row at kDCLFGrassCollisionPerFrame in its layout.
void DCLFGrassCollisionStatics()
{
	const DeviceRef block = DeviceRefAdd(DCLFGrassDraw(), kDCLFGrassCollisionPerFrame);
	const uint4 first = DeviceLoad(uint4, block, 4);
	const uint4 second = DeviceLoad(uint4, DeviceRefAdd(block, 16), 4);
	GrassCollision::PosOffset = asfloat(first.xy);
	GrassCollision::ArrayOrigin = first.zw;
	GrassCollision::ValidMargin = asint(second.xy);
	GrassCollision::TimeDelta = asfloat(second.z);
	GrassCollision::BoundingBoxCount = second.w;
	GrassCollision::CameraHeightDelta = asfloat(DeviceLoad(uint, DeviceRefAdd(block, 32), 4));
}
#		endif
#	endif  // GRASS_COLLISION

#	ifdef GRASS_OPTIMIZATIONS
// Culling writes source indices, fade, flags and wind values for each visible instance.
ByteAddressBuffer InstanceRecords : register(t2);
// Packed instance transforms and group origins share the culling shader's source pools.
ByteAddressBuffer GrassInstances : register(t3);
StructuredBuffer<GrassInstance::CullGroup> GrassGroups : register(t4);
// Cached normal length from the texture's complex-grass test.
StructuredBuffer<float> GrassTextureNormalLength : register(t5);

// Field offsets must match CullBucketCB.
cbuffer GrassBucket : register(b13)
{
	uint GrassBucketGroupCount : packoffset(c0.x);
	uint GrassGroupBase : packoffset(c0.w);
	uint GrassOutputOffset : packoffset(c1.y);
	float GrassComplexThreshold : packoffset(c3.z);
	float3 GrassCanopyHeights : packoffset(c5);
};
#	endif

#	if !defined(DCLF_PULLED)
// The engine's per-instance fade, bound by vanilla grass setup.
cbuffer cb7 : register(b7)
{
	float4 cb7[1];
}

cbuffer cb8 : register(b8)
{
	float4 cb8[240];
}
#	endif  // !DCLF_PULLED

float3 CalculateWindDisplacement(VS_INPUT input, float windTimer)
{
	float windPower = WindVector.z * (GrassInstance::WindScalar(input.InstanceData1.xy, windTimer) *
										 (0.5 * (input.Color.w * input.Color.w)));

	return float3(WindVector.xy, 0) * windPower;
}

#	ifdef GRASS_LIGHTING
// The bounds fallback marks the canopy fully exposed.
float GetCanopyHeight(VS_INPUT input, float canopyHeight)
{
	return canopyHeight < 0.0 ? 1.0 : saturate(input.Position.z / max(canopyHeight, 1.0));
}

// A pivot below the root gives the clump a dome-shaped normal field.
float3 GetClumpNormal(VS_INPUT input, float3x3 world3x3, float canopyHeight)
{
	return mul(world3x3, input.Position.xyz + float3(0, 0, 0.5 * max(abs(canopyHeight), 1.0)));
}

float4 GetMSPosition(VS_INPUT input, float3x3 world3x3)
#	else
float4 GetMSPosition(VS_INPUT input)
#	endif
{
	float3 inputPosition = input.Position.xyz * (input.InstanceData4.yyy * ScaleMask.xyz + float3(1, 1, 1));

#	ifdef GRASS_LIGHTING
	float3 transformedPosition = mul(world3x3, inputPosition);
	float4 msPosition;
	msPosition.xyz = input.InstanceData1.xyz + transformedPosition;
#	else
	float3 instancePosition;
	instancePosition.z = dot(
		float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w), inputPosition);
	instancePosition.x = dot(input.InstanceData2.xyz, inputPosition);
	instancePosition.y = dot(input.InstanceData3.xyz, inputPosition);

	float4 msPosition;
	msPosition.xyz = input.InstanceData1.xyz + instancePosition;
#	endif
	msPosition.w = 1;

	return msPosition;
}

#	if !defined(DCLF_PULLED)
// Engine draws use the instance stream and PerGeometry transforms, including grass not yet resident in a bucket.
VS_OUTPUT VanillaVertex(VS_INPUT input)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;

#	ifdef GRASS_LIGHTING
	float3x3 world3x3 = float3x3(input.InstanceData2.xyz, input.InstanceData3.xyz, float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w));
	float4 msPosition = GetMSPosition(input, world3x3);
#	else
	float4 msPosition = GetMSPosition(input);
#	endif

#	if !defined(RENDER_DEPTH)
	float4 previousMsPosition = msPosition;
#	endif

#	ifdef GRASS_COLLISION
	float3 displacement, previousDisplacement;
#		ifdef GRASS_OPTIMIZATIONS
	GrassCollision::GetDisplacedPosition(input, mul(World, msPosition).xyz, mul(World, float4(input.InstanceData1.xyz, 1.0)).xyz, displacement, previousDisplacement);
#		else
	GrassCollision::GetDisplacedPosition(input, msPosition.xyz, displacement, previousDisplacement);
#		endif
	msPosition.xyz += displacement;
#	endif  // GRASS_COLLISION

	msPosition.xyz += CalculateWindDisplacement(input, WindTimer);

	float4 projSpacePosition = mul(WorldViewProj, msPosition);
	vsout.HPosition = projSpacePosition;
	vsout.TexCoord = input.TexCoord.xy;

#	ifdef GRASS_OPTIMIZATIONS
	// Grass Optimizations skips the engine's fade-buffer upload.
	float perInstanceFade = 1.0;
#	else
	float perInstanceFade = dot(cb8[(asuint(cb7[0].x) >> 2)].xyzw, Math::IdentityMatrix[(asint(cb7[0].x) & 3)].xyzw);
#	endif
	float distanceFade = 1 - saturate((length(projSpacePosition.xyz) - AlphaParam1) / AlphaParam2);

#	if defined(RENDER_DEPTH)
#		ifndef GRASS_OPTIMIZATIONS
	vsout.Depth = projSpacePosition.zw;
#		endif
	vsout.Fade = distanceFade * perInstanceFade;
#	else
	vsout.Color = float4(input.Color.xyz, distanceFade * perInstanceFade);
	vsout.WorldPosition = mul(World, msPosition).xyz;

#		ifdef GRASS_COLLISION
	previousMsPosition.xyz += previousDisplacement;
#		endif  // GRASS_COLLISION
	previousMsPosition.xyz += CalculateWindDisplacement(input, PreviousWindTimer);
	vsout.PreviousWorldPosition = mul(PreviousWorld, previousMsPosition).xyz;

#		ifdef GRASS_LIGHTING
	vsout.VertexNormal.xyz = mul(world3x3, input.Normal.xyz * 2.0 - 1.0);
	vsout.VertexNormal.w = GetCanopyHeight(input, Permutation::GrassCanopyHeight);
	vsout.ClumpNormal = GetClumpNormal(input, world3x3, Permutation::GrassCanopyHeight);
#		else
	float3 instanceNormal = float3(input.InstanceData2.z, input.InstanceData3.zw);
	vsout.DirLightAngle = dot(DirLightDirection.xyz, instanceNormal);
#			ifndef GRASS_OPTIMIZATIONS
	vsout.ViewSpacePosition = mul(WorldView, msPosition).xyz;
#			endif
#		endif
#	endif

#	ifdef GRASS_OPTIMIZATIONS
	// A negative value makes the pixel shader classify the texture.
	vsout.IsComplex = -1.0;
#	endif
	return vsout;
}
#	endif  // !DCLF_PULLED

#	if defined(DCLF_PULLED)
// GO's instance path (below) for one of DCLF's instances: a_origin its shape's (Grass Optimizations' e0.xyz), a_frame the cull's
// InstanceFrame (e1: windCur, windPrev, fade, flags). Precise throughout: the Z-prepass and the resolve each compute the position, and the
// resolve compares its depth with the Z-prepass's; precise does not reach into a called function, so the instance transform is written
// out here and Grass Collision's functions are precise themselves (GRASS_COLLISION_EXTERNAL).
VS_OUTPUT DCLFGrassVertex(VS_INPUT input, float3 a_origin, uint4 a_frame, uint a_bucket)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	vsout.TexCoord = input.TexCoord.xy;
#		if !defined(DCLF_GRASS_IDS)
	vsout.Bucket = a_bucket;
#		endif
	const float windCur = asfloat(a_frame.x), windPrev = asfloat(a_frame.y), fade = asfloat(a_frame.z);

	// GetMSPosition's instance transform (both of its forms are these three products).
	precise float3 inputPosition = input.Position.xyz * (input.InstanceData4.yyy * ScaleMask.xyz + float3(1, 1, 1));
	precise float3 instancePosition;
	instancePosition.x = dot(input.InstanceData2.xyz, inputPosition);
	instancePosition.y = dot(input.InstanceData3.xyz, inputPosition);
	instancePosition.z = dot(float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w), inputPosition);
	precise float3 localPosition = input.InstanceData1.xyz + instancePosition;
	// The origin is made eye-relative first. Everything below adds to that small value, so nothing rounds at world magnitude.
	precise float3 relativeOrigin = a_origin - FrameBuffer::CameraPosAdjust.xyz;
	precise float3 eyeRel = relativeOrigin + localPosition;

#		if !defined(RENDER_DEPTH)
	precise float3 previousEyeRel = (a_origin - FrameBuffer::CameraPreviousPosAdjust.xyz) + localPosition;
#		endif

#		ifdef GRASS_COLLISION
	[branch] if ((a_frame.w & kDCLFGrassInCollisionRange) != 0 && DCLFGrassDrawUint(kDCLFGrassCollisionIndex) != kDCLFGrassNone)
	{
		DCLFGrassCollisionStatics();
		precise float3 collisionCentre = relativeOrigin + input.InstanceData1.xyz;
		precise float3 displacement, previousDisplacement;
		GrassCollision::GetDisplacedPosition(input, eyeRel, collisionCentre, displacement, previousDisplacement);
		eyeRel += displacement;
#			if !defined(RENDER_DEPTH)
		previousEyeRel += previousDisplacement;
#			endif
	}
#		endif

	precise float vertexTerm = WindVector.z * (0.5 * (input.Color.w * input.Color.w));
	eyeRel += float3(WindVector.xy, 0) * (windCur * vertexTerm);
	precise float4 projSpacePosition = mul(FrameBuffer::CameraViewProj, float4(eyeRel, 1.0));
	vsout.HPosition = projSpacePosition;

#		if defined(RENDER_DEPTH)
	vsout.Fade = fade;
#		else
	previousEyeRel += float3(WindVector.xy, 0) * (windPrev * vertexTerm);
	vsout.Color = float4(input.Color.xyz, fade);
#			ifndef GRASS_LIGHTING
	float3 instanceNormal = float3(input.InstanceData2.z, input.InstanceData3.zw);
	vsout.DirLightAngle = saturate(dot(DirLightDirection.xyz, instanceNormal));
#			endif
	vsout.WorldPosition = eyeRel;
	vsout.PreviousWorldPosition = previousEyeRel;
	vsout.Bucket |= (a_frame.w & kDCLFGrassSimpleShading) != 0 ? kDCLFGrassPackedFar : 0u;
	vsout.Bucket |= (a_frame.w & kDCLFGrassTierMask) << kDCLFGrassPackedTierShift;
#			ifdef GRASS_LIGHTING
	float3x3 world3x3 = float3x3(input.InstanceData2.xyz, input.InstanceData3.xyz, float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w));
	vsout.VertexNormal.xyz = mul(world3x3, input.Normal.xyz * 2.0 - 1.0);
	const float canopyHeight = asfloat(DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketCanopyHeight + 4 * (a_frame.w & kDCLFGrassTierMask)), 4));
	vsout.VertexNormal.w = GetCanopyHeight(input, canopyHeight);
	vsout.ClumpNormal = GetClumpNormal(input, world3x3, canopyHeight);
#			endif
#		endif

	return vsout;
}

// The pixel stages' values from the bucket's row, made per vertex so the pixel stages need not read the row: the diffuse, the
// pass's sampler, the alpha reference and the complex grass test (a normal map in the diffuse's lower half). The test reads the
// texel the row packs (GrassInstances::PackLayoutTexel), or the diffuse's own last-row texel when the row has none.
uint4 DCLFGrassPixelValues()
{
	const uint4 textures = DeviceLoad(uint4, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketTextures), 4);  // diffuse, samplers, alpha ref
#		if defined(RENDER_DEPTH)
	const uint samplerIndex = textures.y;
#		else
	const uint samplerIndex = textures.z;
#		endif
	uint complex = 0;
#		if defined(GRASS_LIGHTING)
	// A True PBR diffuse is never an atlas, whatever its texel holds. The depth pass draws it with the same program as other grass.
	const uint flags = DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketFlags), 4);
	const uint packedTexel = DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketLayoutTexel), 4);
	float3 layoutTexel;
	[branch] if (packedTexel >> 31)
		layoutTexel = float3(packedTexel & 1023u, (packedTexel >> 10) & 1023u, (packedTexel >> 20) & 1023u) / 1023.0;
	else
	{
		Texture2D<float4> diffuse = ResourceDescriptorHeap[NonUniformResourceIndex(textures.x)];
		float x, y;
		diffuse.GetDimensions(x, y);
		layoutTexel = diffuse.Load(int3(0, (int)y - 1, 0)).xyz;
	}
	const float3 complexTest = layoutTexel * 2.0 - 1.0;
	// Reject diffuse texels that resemble unit normals but point below the surface.
	complex = (complexTest.z > 0.0 && abs(length(complexTest) - 1.0) < SharedData::grassLightingSettings.ComplexGrassThreshold) ? 1u : 0u;
	complex = (flags & kDCLFGrassBucketTruePbr) ? 0u : complex;
#		endif
	return uint4(textures.x, samplerIndex, textures.w, complex);
}

// The shape's row, its origin and the cull's values (unpacked InstanceFrame) of instance slot a_index.
struct DCLFGrassInstance
{
	DeviceRef shape;
	float3 origin;
	uint4 frame;
};
DCLFGrassInstance DCLFGrassInstanceAt(uint a_index)
{
	DCLFGrassInstance instance;
	const uint shapeSlot = DeviceLoad(uint, DeviceRefAdd(DCLFGrassTable(kDCLFGrassOwners), 4 * a_index), 4);
	instance.shape = DeviceRefAdd(DCLFGrassTable(kDCLFGrassShapes), 32 * shapeSlot);
	instance.origin = asfloat(DeviceLoad(uint3, instance.shape, 4));
	const uint2 packedFrame = DeviceLoad(uint2, DeviceRefAdd(DCLFGrassTable(kDCLFGrassFrame), kDCLFGrassFrameStride * a_index), 8);
	instance.frame = uint4(asuint(f16tof32(packedFrame.x)), asuint(f16tof32(packedFrame.x >> 16)), asuint(float(packedFrame.y & 0xFFFFu) / 65535.0), packedFrame.y >> 16);
	return instance;
}

// The engine's instance record (TEXCOORD4-7, R16G16B16A16_FLOAT each).
void DCLFGrassInstanceData(uint a_index, inout VS_INPUT a_input)
{
	const DeviceRef record = DeviceRefAdd(DCLFGrassTable(kDCLFGrassInstances), 32 * a_index);
	const uint4 low = DeviceLoad(uint4, record, 16);
	const uint4 high = DeviceLoad(uint4, DeviceRefAdd(record, 16), 16);
	a_input.InstanceData1 = float4(DCLFHalf2(low.x), DCLFHalf2(low.y));
	a_input.InstanceData2 = float4(DCLFHalf2(low.z), DCLFHalf2(low.w));
	a_input.InstanceData3 = float4(DCLFHalf2(high.x), DCLFHalf2(high.y));
	a_input.InstanceData4 = float4(DCLFHalf2(high.z), DCLFHalf2(high.w));
}

// The vertex attributes of a_vertex, as the engine's input layout for the mesh's vertex layout has them (one stream).
// GrassInstances::MeshRow: the vertex ref, then the vertex layout, index count and vertex stride at 16.
void DCLFGrassMeshVertex(DeviceRef a_vertices, uint4 a_meshLayout, uint a_vertex, inout VS_INPUT a_input)
{
	DCLFDrawVertexLayout = a_meshLayout.xy;
	DCLFStream first, second;
	first.address = a_vertices;
	first.stride = a_meshLayout.w;
	second.address = DeviceRef(0, 0);
	second.stride = 0;
	DCLFStreamsAt(a_vertex, first, second);
	a_input.Position = DCLFPullPosition(first, second);
	a_input.TexCoord = DCLFPullHalf2(1, first, second);
	a_input.Normal = DCLFPullUnorm4(3, 0, first, second);
	a_input.Color = DCLFPullUnorm4(5, 0, first, second);
}

// The index arena's ranges (GrassIndicesCS): a mesh's R16 indices, then a word per lead, which has the lead's triangle in its low half.
// An index past the mesh's vertices is a copied vertex, whose number is in the high half.
struct DCLFGrassLeads
{
	DeviceRef words;
	uint vertexCount;
};
DCLFGrassLeads DCLFGrassLeadsOf(uint2 a_range, uint a_indexCount)  // MeshRow's first index and vertex count
{
	DCLFGrassLeads leads;
	leads.words = DeviceRefAdd(DCLFGrassTable(kDCLFGrassIndexArena), 2 * (a_range.x + ((a_indexCount + 1) & ~1u)));
	leads.vertexCount = a_range.y;
	return leads;
}
uint DCLFGrassLeadWord(DCLFGrassLeads a_leads, uint a_lead) { return DeviceLoad(uint, DeviceRefAdd(a_leads.words, 4 * a_lead), 4); }
uint DCLFGrassVertexOf(DCLFGrassLeads a_leads, uint a_index)
{
	[branch] if (a_index >= a_leads.vertexCount)
		return DCLFGrassLeadWord(a_leads, a_index) >> 16;
	return a_index;
}

#		if defined(DCLF_GRASS_RESOLVE)
#			if defined(VSHADER)
// The resolve's fullscreen triangle. It is empty when the program draws no grass this frame (DrawsHeader::colourDraws).
float4 main(uint a_vertex : SV_VertexID) : SV_Position
{
	if (DeviceLoad(uint, DeviceRefAdd(DCLFGrassDraws, 8 + 4 * DCLFGrassProgram), 4) == 0)
		return float4(0, 0, 0, 1);
	return float4(a_vertex == 1 ? 3.0 : -1.0, a_vertex == 2 ? 3.0 : -1.0, 0.0, 1.0);
}
#			endif
#		else
// The draw's vertex offset holds its draw slot, bucket * 3 + tier, above 16 bits (GrassArgsCS), and its R16 indices come from the
// index arena. Vulkan's SV_VertexID adds the vertex offset to the index; D3D12's does not, and Shader Model 6.8 gives the offset as
// SV_StartVertexLocation. Below 6.8 the draw slot is the instance's own bucket and tier, a longer chain of loads.
// The draw's instance a_instance (SV_InstanceID counts from the draw's firstInstance: its range of the visible list) is the visible
// list's entry, an instance slot; its owner is its shape.
#		if defined(DCLF_START_INSTANCE)
#			define DCLF_GRASS_START_VERTEX_INPUT , uint a_startVertex : SV_StartVertexLocation
#		else
#			define DCLF_GRASS_START_VERTEX_INPUT
#		endif
VS_OUTPUT main(uint a_vertex : SV_VertexID, uint a_instance : SV_InstanceID DCLF_START_INSTANCE_INPUT DCLF_GRASS_START_VERTEX_INPUT)
{
#		if !defined(__spirv__) && !defined(DCLF_START_INSTANCE)
	a_instance += DCLFGrassInstanceWord;  // D3D12: the draw's first instance, from its push word
#		endif
	DCLF_ADD_START_INSTANCE(a_instance);
	const uint index = DeviceLoad(uint, DeviceRefAdd(DCLFGrassTable(kDCLFGrassVisible), 4 * a_instance), 4);
	const DCLFGrassInstance instance = DCLFGrassInstanceAt(index);
#		if defined(__spirv__)
	uint drawSlot = a_vertex >> 16;
#		elif defined(DCLF_START_INSTANCE)
	uint drawSlot = a_startVertex >> 16;
#		else
	uint drawSlot = DeviceLoad(uint, DeviceRefAdd(instance.shape, 12), 4) * kDCLFGrassTiers + (instance.frame.w & kDCLFGrassTierMask);
#		endif
#		if defined(DCLF_VERTEX_WAVE_ONE_DRAW)
	// The wave's lanes are one draw's (ShaderPrograms.cpp), so the bucket's and the mesh's rows are read once a wave.
	drawSlot = WaveReadLaneFirst(drawSlot);
#		endif
	const uint bucket = drawSlot / kDCLFGrassTiers;
	const uint tier = drawSlot - bucket * kDCLFGrassTiers;
	DCLFGrassStatics(bucket);
	const uint meshSlot = DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketRow, 4 * tier), 4);
	if (meshSlot == kDCLFGrassNone)
		return (VS_OUTPUT)0;
	const DeviceRef mesh = DeviceRefAdd(DCLFGrassTable(kDCLFGrassMeshes), kDCLFGrassMeshStride * meshSlot);
	VS_INPUT input;
	const uint4 meshLayout = DeviceLoad(uint4, DeviceRefAdd(mesh, 16), 8);
	const uint lead = a_vertex & 0xFFFFu;
	const uint vertex = DCLFGrassVertexOf(DCLFGrassLeadsOf(DeviceLoad(uint2, DeviceRefAdd(mesh, 32), 8), meshLayout.z), lead);
	DCLFGrassMeshVertex(DeviceLoad(uint2, mesh, 8), meshLayout, vertex, input);
	DCLFGrassInstanceData(index, input);
	VS_OUTPUT vsout = DCLFGrassVertex(input, instance.origin, instance.frame, bucket);
	const uint4 values = DCLFGrassPixelValues();
	vsout.BucketPixel = uint4(values.x, values.y | (values.w << 15) | (lead << 16), values.z, index + 1);
	return vsout;
}
#		endif  // DCLF_GRASS_RESOLVE
#	elif defined(GRASS_OPTIMIZATIONS)
// Captured instances retain upstream's vertex input layout.
VS_OUTPUT main(VS_INPUT input, uint instanceID : SV_InstanceID)
{
	[branch] if (GrassBucketGroupCount == GrassInstance::VanillaDrawMarker) return VanillaVertex(input);

	VS_OUTPUT vsout = (VS_OUTPUT)0;

	const uint4 record = InstanceRecords.Load4((GrassOutputOffset + instanceID) * GrassInstance::RecordStride);
	GrassInstance::Decode(GrassInstances.Load4(record.x * GrassInstance::Stride), input.InstanceData1, input.InstanceData2, input.InstanceData3, input.InstanceData4);

	uint groupIndex, flags;
	float fade;
	GrassInstance::UnpackRecord(record.y, groupIndex, fade, flags);
	const float2 wind = asfloat(record.zw);
	const float3 origin = GrassGroups[GrassGroupBase + groupIndex].Origin;
	const float normalLength = GrassTextureNormalLength[0];
	vsout.IsComplex = normalLength > 0.0 ? (float)(abs(normalLength - 1.0) < GrassComplexThreshold) : -1.0;
	vsout.TexCoord = input.TexCoord.xy;

#		ifdef GRASS_LIGHTING
	float3x3 world3x3 = float3x3(input.InstanceData2.xyz, input.InstanceData3.xyz, float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w));
	float4 msPosition = GetMSPosition(input, world3x3);
#		else
	float4 msPosition = GetMSPosition(input);
#		endif
	msPosition.xyz += origin;

#		if !defined(RENDER_DEPTH)
	float4 previousMsPosition = msPosition;
#		endif

#		ifdef GRASS_COLLISION
	[branch] if (flags & GrassInstance::FlagCollision)
	{
		// The group origin is already applied, so applying World here would add it twice.
		const float3 collisionPos = msPosition.xyz - FrameBuffer::CameraPosAdjust.xyz;
		const float3 collisionCentre = input.InstanceData1.xyz + origin - FrameBuffer::CameraPosAdjust.xyz;
		float3 displacement, previousDisplacement;
		GrassCollision::GetDisplacedPosition(input, collisionPos, collisionCentre, displacement, previousDisplacement);
		msPosition.xyz += displacement;
#			if !defined(RENDER_DEPTH)
		previousMsPosition.xyz += previousDisplacement;
#			endif
	}
#		endif

	const float vertexTerm = WindVector.z * (0.5 * (input.Color.w * input.Color.w));
	msPosition.xyz += float3(WindVector.xy, 0) * (wind.x * vertexTerm);
	const float3 eyeRel = msPosition.xyz - FrameBuffer::CameraPosAdjust.xyz;
	const float4 projSpacePosition = mul(FrameBuffer::CameraViewProj, float4(eyeRel, 1.0));
	vsout.HPosition = projSpacePosition;

#		if defined(RENDER_DEPTH)
	vsout.Fade = fade;
#		else
	previousMsPosition.xyz += float3(WindVector.xy, 0) * (wind.y * vertexTerm);
	vsout.Color = float4(input.Color.xyz, fade);
#			ifndef GRASS_LIGHTING
	float3 instanceNormal = float3(input.InstanceData2.z, input.InstanceData3.zw);
	vsout.DirLightAngle = dot(DirLightDirection.xyz, instanceNormal);
#			endif
	vsout.WorldPosition = eyeRel;
	vsout.PreviousWorldPosition = previousMsPosition.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
	vsout.IsFar = (flags & GrassInstance::FlagSimpleShading) ? 1.0 : 0.0;
	vsout.LodTier = (float)(flags >> GrassInstance::FlagTierShift);
#			ifdef GRASS_LIGHTING
	vsout.VertexNormal.xyz = mul(world3x3, input.Normal.xyz * 2.0 - 1.0);
	const float canopyHeight = GrassCanopyHeights[flags >> GrassInstance::FlagTierShift];
	vsout.VertexNormal.w = GetCanopyHeight(input, canopyHeight);
	vsout.ClumpNormal = GetClumpNormal(input, world3x3, canopyHeight);
#			endif
#		endif

	return vsout;
}
#	else  // GRASS_OPTIMIZATIONS

VS_OUTPUT main(VS_INPUT input)
{
	return VanillaVertex(input);
}

#	endif  // GRASS_OPTIMIZATIONS

#endif  // VSHADER || DCLF_GRASS_RESOLVE

typedef VS_OUTPUT PS_INPUT;

#ifdef GRASS_LIGHTING
struct PS_OUTPUT
{
#	if defined(RENDER_DEPTH)
	float4 PS: SV_Target0;
#	else
	float4 Diffuse: SV_Target0;
	float2 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#	endif  // RENDER_DEPTH
};
#else
struct PS_OUTPUT
{
#	if defined(RENDER_DEPTH)
	float4 PS: SV_Target0;
#	else
	float4 Diffuse: SV_Target0;
	float2 MotionVectors: SV_Target1;
	float4 Normal: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#	endif
};
#endif

#ifdef PSHADER
// The grass textures' samples at a_uv, whose derivatives are the texture coordinate's times a_scale.
#	if defined(DCLF_GRASS_RESOLVE)
// The pixel's screen derivatives, which the resolve's main sets: the texture coordinate's (the biased ones for the mip bias, which
// SampleGrad does not take) and the eye-relative position's.
static float2 DCLFGrassUvDdx, DCLFGrassUvDdy, DCLFGrassBiasedUvDdx, DCLFGrassBiasedUvDdy;
static float3 DCLFGrassPositionDdx, DCLFGrassPositionDdy;
static float DCLFGrassMipScale;
#		define GRASS_SAMPLE(a_texture, a_sampler, a_uv, a_scale) a_texture.SampleGrad(a_sampler, a_uv, DCLFGrassBiasedUvDdx * (a_scale), DCLFGrassBiasedUvDdy * (a_scale))
#		define GRASS_FACE_NORMAL(a_position, a_view, a_fallback) PBR::GetThinSurfaceFaceNormal(DCLFGrassPositionDdx, DCLFGrassPositionDdy, a_view, a_fallback)
#		define GRASS_TBN(a_normal, a_position, a_uv) GrassLighting::CalculateTBN(a_normal, -DCLFGrassPositionDdx, -DCLFGrassPositionDdy, DCLFGrassUvDdx, DCLFGrassUvDdy)
#		define CAUSTICS_POSITION_DDX (DCLFGrassPositionDdx.xy * DCLFGrassMipScale)
#		define CAUSTICS_POSITION_DDY (DCLFGrassPositionDdy.xy * DCLFGrassMipScale)
#		define GRASS_PIXEL_MAIN DCLFGrassShade
#	else
#		define GRASS_SAMPLE(a_texture, a_sampler, a_uv, a_scale) a_texture.SampleBias(a_sampler, a_uv, SharedData::MipBias)
#		define GRASS_FACE_NORMAL(a_position, a_view, a_fallback) PBR::GetThinSurfaceFaceNormal(a_position, a_view, a_fallback)
#		define GRASS_TBN(a_normal, a_position, a_uv) GrassLighting::CalculateTBN(a_normal, -(a_position), a_uv)
#		define GRASS_PIXEL_MAIN main
#	endif

#	if defined(DCLF_PULLED)
// The pass's textures and samplers by descriptor heap index: the bucket's (set by DCLFGrassPixelStatics), the frame's
// shadow mask (the draw row's). A multi-draw's waves may mix buckets, so the indices are non-uniform. PerFrame (b0) is not read.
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
#		define SampBaseSampler DCLFGrassSamplerAt(DCLFGrassSampler)
// Physical Sky's sun transmittance reads the engine's s1 and s7 here; the pulled draw has the bucket's linear sampler for both.
// It clamps where s7 wraps, which only differs at the LUT's edge texels.
#		define SampShadowMaskSampler SampBaseSampler
#		define SampPhysicalSkyWrapSampler SampBaseSampler
#		define TexBaseSampler DCLFGrassTextureAt(DCLFGrassDiffuse)
#		define TexShadowMaskSampler DCLFGrassTextureAt(DCLFGrassShadowMask)
#		if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
// PerMaterial (b1) from the bucket's row: TruePBR's material, which GrassShared reads at capture.
static uint PBRFlags;
static float3 PBRParams1;  // roughness scale, specular level, emissive scale
static float4 PBRParams2;  // subsurface color, subsurface opacity
static float4 PBRParams3;  // fuzz color, fuzz weight
static float4 PBRParams4;  // subsurface balance, front/back specular weights, back roughness scale
static float4 PBRParams5;  // fuzz roughness in x (negative uses base roughness); y, the displacement scale, stays 0
static uint DCLFGrassNormal, DCLFGrassRmaos, DCLFGrassFeatures, DCLFGrassFuzz, DCLFGrassEmissive, DCLFGrassPbrSampler;
#			define SampNormalSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#			define SampRMAOSSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#			define SampSubsurfaceSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#			define SampFuzzSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#			define SampEmissiveSampler DCLFGrassSamplerAt(DCLFGrassPbrSampler)
#			define TexNormalSampler DCLFGrassTextureAt(DCLFGrassNormal)
#			define TexRMAOSSampler DCLFGrassTextureAt(DCLFGrassRmaos)
#			define TexSubsurfaceSampler DCLFGrassTextureAt(DCLFGrassFeatures)
#			define TexFuzzSampler DCLFGrassTextureAt(DCLFGrassFuzz)
#			define TexEmissiveSampler DCLFGrassTextureAt(DCLFGrassEmissive)
// The bucket row carries no displacement texture or scale, so PBRParams5.y is 0 and the parallax branch never samples this.
#			define TexDisplacementSampler DCLFGrassTextureAt(DCLFGrassNormal)
#		endif

// The pixel stage's statics, first in its main: the bucket's diffuse, sampler and alpha reference as the vertex stage passed them.
// The colour stages then read DCLFGrassStatics and the rest of the bucket's row. The depth stage reads no row.
void DCLFGrassPixelStatics(PS_INPUT a_input)
{
	// The bucket's alpha reference takes the engine's (b11) place.
#		if defined(RENDER_DEPTH)
	DCLFGrassDiffuse = a_input.BucketPixel.x;
	DCLFGrassSampler = a_input.BucketPixel.y & 0x7FFFu;
	AlphaTestRefRS = asfloat(a_input.BucketPixel.z);
#		else
	DCLFGrassStatics(GRASS_BUCKET(a_input));
	const uint4 textures = DeviceLoad(uint4, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketTextures), 4);
	DCLFGrassDiffuse = textures.x;
	DCLFGrassSampler = textures.z;
	AlphaTestRefRS = asfloat(textures.w);
	DCLFGrassShadowMask = DCLFGrassDrawUint(kDCLFGrassShadowMaskIndex);
#			if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
	PBRFlags = DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketPbrFlags), 4);
	const uint4 pbrTextures = DeviceLoad(uint4, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketPbrTextures), 4);
	DCLFGrassNormal = pbrTextures.x;
	DCLFGrassRmaos = pbrTextures.y;
	DCLFGrassFeatures = pbrTextures.z;
	DCLFGrassPbrSampler = pbrTextures.w;
	PBRParams1 = asfloat(DeviceLoad(uint3, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketPbrParams1), 4));
	PBRParams2 = asfloat(DeviceLoad(uint4, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketPbrParams2), 4));
	PBRParams3 = asfloat(DeviceLoad(uint4, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketPbrParams3), 4));
	PBRParams4 = asfloat(DeviceLoad(uint4, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketPbrParams4), 4));
	PBRParams5 = float4(asfloat(DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketFuzzRoughness), 4)), 0, 0, 0);
	const uint2 fuzzEmissive = DeviceLoad(uint2, DeviceRefAdd(DCLFGrassBucketRow, kDCLFGrassBucketFuzzEmissive), 4);
	DCLFGrassFuzz = fuzzEmissive.x;
	DCLFGrassEmissive = fuzzEmissive.y;
#			endif
#		endif
}

#		if defined(DCLF_TEX_FEEDBACK)
#			include "Common/DCLFTextureFeedback.hlsli"
// The bucket's word follows the material slots' (TextureFeedback::kSlots).
void DCLFGrassFeedback(uint a_bucket, float2 a_uv, float2 a_scale, uint2 a_pixel)
{
	const float2 dx = DCLFGrassUvDdx * a_scale, dy = DCLFGrassUvDdy * a_scale;
	if (DCLFTextureFeedbackPixel(a_pixel))
		DCLFReportTexture(DeviceLoad(uint2, DeviceRefAdd(DCLFGrassDraw(), kDCLFGrassFeedback), 4), 65536 + a_bucket, dx, dy);
}
#		endif
#	else
SamplerState SampBaseSampler : register(s0);
SamplerState SampShadowMaskSampler : register(s1);
#	if defined(PHYSICAL_SKY)
SamplerState SampPhysicalSkyWrapSampler : register(s7);
#	endif
#	if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
SamplerState SampNormalSampler : register(s2);
SamplerState SampRMAOSSampler : register(s3);
SamplerState SampSubsurfaceSampler : register(s4);
SamplerState SampFuzzSampler : register(s5);
SamplerState SampEmissiveSampler : register(s6);
#	endif

Texture2D<float4> TexBaseSampler : register(t0);
Texture2D<float4> TexShadowMaskSampler : register(t1);
#	if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
Texture2D<float4> TexNormalSampler : register(t2);
Texture2D<float4> TexRMAOSSampler : register(t3);
// Texture-set slot 8 (featuresTexture0): sRGB subsurface color in RGB, linear opacity in alpha.
Texture2D<float4> TexSubsurfaceSampler : register(t4);
// Texture-set slot 7 (featuresTexture1): sRGB fuzz color in RGB, linear weight in alpha.
Texture2D<float4> TexFuzzSampler : register(t5);
// Texture-set slot 3: linear emissive color in RGB.
Texture2D<float4> TexEmissiveSampler : register(t6);
// Texture-set slot 4: linear displacement height in red.
Texture2D<float4> TexDisplacementSampler : register(t7);
#	endif

cbuffer PerFrame : register(b0)
{
	float4 cb0_1[2] : packoffset(c0);
	float4 VPOSOffset : packoffset(c2);
	float4 cb0_2[7] : packoffset(c3);
}

cbuffer AlphaTestRefCB : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}
#	endif  // DCLF_PULLED

#	if defined(GRASS_CULLED_INSTANCES) && !defined(RENDER_DEPTH)
float GetLODBrightness(float tier)
{
	const float brightness = tier > 1.5 ? SharedData::grassLightingSettings.FarLODBrightness : SharedData::grassLightingSettings.MidLODBrightness;
	return lerp(1.0, brightness, saturate(tier));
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
#		include "Skylighting/Skylighting.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(WATER_EFFECTS)
#		include "WaterEffects/WaterCaustics.hlsli"
#	endif

#	define LinearSampler SampBaseSampler

#	include "Common/ShadowSampling.hlsli"

#	if defined(DCLF_GRASS_IDS)
// The Z-prepass's IDs: the instance slot + 1 (0: no grass) and the triangle's lead. The draw is one bucket's tier, which the instance gives
// again. SV_PrimitiveID would name the triangle too, but the hardware gives it by not sharing vertices between triangles.
uint2 main(PS_INPUT input) : SV_Target0
{
	DCLFGrassPixelStatics(input);
	const float2 uv = float2(input.TexCoord.x, input.TexCoord.y * ((input.BucketPixel.y & (1u << 15)) != 0 ? 0.5 : 1.0));
	if (input.Fade * GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, uv, 1.0).w - AlphaTestRefRS < 0)
		discard;
	return uint2(input.BucketPixel.w, input.BucketPixel.y >> 16);
}
#	elif defined(GRASS_LIGHTING)
#		if defined(TRUE_PBR)
#			if !defined(DCLF_PULLED)
cbuffer PerMaterial : register(b1)
{
	uint PBRFlags : packoffset(c0.x);
	float3 PBRParams1 : packoffset(c0.y);  // roughness scale, specular level, emissive scale
	float4 PBRParams2 : packoffset(c1);    // subsurface color, subsurface opacity
	float4 PBRParams3 : packoffset(c2);    // fuzz color, fuzz weight
	float4 PBRParams4 : packoffset(c3);    // subsurface balance, front/back specular weights, back roughness scale
	float4 PBRParams5 : packoffset(c4);    // fuzz roughness (negative uses base roughness), displacement scale
};
#			endif

#		endif
#		include "Common/LightingEval.hlsli"
#		include "GrassLighting/GrassLighting.hlsli"

#		if defined(WETNESS_EFFECTS)
#			include "WetnessEffects/WetnessEffects.hlsli"
#		endif

#		if defined(TRUE_PBR)
PS_OUTPUT GRASS_PIXEL_MAIN(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;
#			if defined(DCLF_PULLED)
	DCLFGrassPixelStatics(input);
#			endif
#			if defined(DCLF_TEX_FEEDBACK)
	DCLFGrassFeedback(GRASS_BUCKET(input), input.TexCoord.xy, 1.0, uint2(input.HPosition.xy));
#			endif
#			if defined(RENDER_DEPTH)
	float diffuseAlpha = input.Fade * GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, input.TexCoord.xy, 1.0).w;
#			elif defined(DO_ALPHA_TEST)
	// Match the depth pass's UVs and mip selection before applying parallax.
	float4 baseColor = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, input.TexCoord.xy, 1.0);
	float diffuseAlpha = input.Color.w * GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, input.TexCoord.xy, 1.0).w;
#			endif
#			if defined(RENDER_DEPTH) || defined(DO_ALPHA_TEST)
	if ((diffuseAlpha - AlphaTestRefRS) < 0)
		discard;
#			endif
#			if defined(RENDER_DEPTH)
#				ifdef GRASS_OPTIMIZATIONS
	psout.PS.xyz = input.HPosition.zzz;
#				else
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
#				endif
	psout.PS.w = diffuseAlpha;
#				if !defined(RENDER_DEPTH)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#					if defined(GRASS_LIGHTING)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#					endif
#				endif
	return psout;
#			else
	psout.MotionVectors = MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1));

	float3 viewDirection = -normalize(input.WorldPosition.xyz);
	float3 vertexNormal = normalize(input.VertexNormal.xyz);
	float3 clumpNormal = normalize(input.ClumpNormal);
	float3 faceNormal = GRASS_FACE_NORMAL(input.WorldPosition.xyz, viewDirection, vertexNormal);
	const bool sphereNormal = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSphereNormal) != 0;
	// Winding keeps sidedness constant across interpolated blade normals.
	if (!sphereNormal && !frontFace)
		vertexNormal = -vertexNormal;

#				ifdef GRASS_CULLED_INSTANCES
	const bool pbrDetail = GRASS_IS_FAR(input) <= 0.5;
#				else
	const bool pbrDetail = true;
#				endif
	float2 uv = input.TexCoord.xy;
	float3 normal = vertexNormal;
	float4 rawRMAOS = float4(1, 0, 1, 0);
#				ifdef GRASS_CULLED_INSTANCES
	[branch] if (pbrDetail)
#				else
	if (pbrDetail)
#				endif
	{
#				if defined(EXTENDED_MATERIALS)
		[branch] if (SharedData::extendedMaterialSettings.EnableParallax && PBRParams5.y > 0.0 &&
					 (PBRFlags & PBR::Flags::HasDisplacement) != 0)
		{
			// Offset UVs in the model's plane and limit the shift at grazing angles.
			float3 viewDirTS = mul(GRASS_TBN(faceNormal, input.WorldPosition.xyz, uv), viewDirection);
			float heightOffset = GRASS_SAMPLE(TexDisplacementSampler, SampNormalSampler, uv, 1.0).r - 0.5;
			float2 parallaxUV = uv + viewDirTS.xy * (0.02 * PBRParams5.y * heightOffset / lerp(0.3, 1.0, saturate(viewDirTS.z)));

#					if defined(DO_ALPHA_TEST)
			// Keep the original shading UVs when the offset crosses the cutout.
			float4 parallaxColor = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, parallaxUV, 1.0);
			bool insideCutout = input.Color.w * parallaxColor.w >= AlphaTestRefRS;

			parallaxUV = insideCutout ? parallaxUV : uv;
			baseColor.xyz = insideCutout ? parallaxColor.xyz : baseColor.xyz;
#					endif

			uv = parallaxUV;
		}
#				endif
		float4 normalSample = GRASS_SAMPLE(TexNormalSampler, SampNormalSampler, uv, 1.0);
		float3x3 tbn = GRASS_TBN(vertexNormal, input.WorldPosition.xyz, input.TexCoord.xy);
		normal = normalize(mul(GrassLighting::TransformNormal(Math::ReconstructTwoChannelNormal(normalSample.xyz)), tbn));

		rawRMAOS = GRASS_SAMPLE(TexRMAOSSampler, SampRMAOSSampler, uv, 1.0) *
		           float4(PBRParams1.x, 1, 1, PBRParams1.y);
	}
#				ifndef DO_ALPHA_TEST
	float4 baseColor = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, uv, 1.0);
#				endif
	baseColor.xyz = Color::Albedo(ColorManagement::DiffuseToWorking(baseColor.xyz, true));

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	float grassBrightness = 1.0;
	if (SharedData::grassLightingSettings.OverrideComplexGrassSettings)
		grassBrightness *= SharedData::grassLightingSettings.BasicGrassBrightness;

#				ifdef GRASS_CULLED_INSTANCES
	grassBrightness *= GetLODBrightness(GRASS_LOD_TIER(input));
#				endif
	baseColor.xyz *= grassBrightness;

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

	material.BaseColor = Color::LinearToPBRMaterial(Color::PBRMaterialToLinear(baseColor.xyz) * vertexColor);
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

	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);
	float3 dirLightColor = Color::DirectionalLight(SharedData::DirLightColor.xyz);

#				if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
		dirLightColor *= ExponentialHeightFog::GetSunlightFogAttenuation(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
#				endif
#				if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		dirLightColor *= PhysSky::SampleDirLightTr(SampShadowMaskSampler);
		dirLightColor *= PhysSky::GetDirlightTransmittance(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz, SampPhysicalSkyWrapSampler, true);
	}
#				endif
	if (!SharedData::InInterior)
		dirLightColor *= ShadowSampling::GetWorldShadow(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
#				if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(SharedData::GetWaterData(input.WorldPosition.xyz), input.WorldPosition.xyz, input.HPosition.xy);
#				endif

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));
	float dirDetailedShadow = SharedData::InInterior ? 1.0 : shadowColor.x;

	float dirSoftShadow = dirDetailedShadow;
	float skylightingShadowVisibility = 1.0;
#				if defined(SKYLIGHTING)
	sh2 skylightingSH = Skylighting::Sample(input.WorldPosition.xyz, normal, skylightingShadowVisibility);
	if (!SharedData::InInterior)
		dirSoftShadow = min(skylightingShadowVisibility, dirDetailedShadow);
#				endif

#				if defined(WETNESS_EFFECTS)
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewPosition.z);
	float waterHeight = SharedData::GetWaterData(input.WorldPosition.xyz).w;
	float3 wetnessWorldPosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
#					if defined(SKYLIGHTING)
	float wetnessOcclusion = saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1)));
#					else
	float wetnessOcclusion = 1.0;
#					endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessWorldPosition, wetnessWorldPosition, normal, vertexNormal, waterHeight, wetnessOcclusion, nearFactor, -1.0, 0.0, false, false);
#				endif

#				if defined(WETNESS_EFFECTS)
	float wetnessPorosity = 1.0;
	WetnessEffects::ApplySurfaceWetnessAlbedo(material.BaseColor, wetnessState, wetnessPorosity);
#				endif

	PBR::ThinSurface grassSurface = PBR::CreateThinSurface(material, grassNdotV, pbrDetail);

	float3 wetnessDirectSpecularColor = 0;
	float dirFrontContactShadow = 1.0;
#				if defined(SCREEN_SPACE_SHADOWS)
#					ifdef GRASS_OPTIMIZATIONS
	if (!SharedData::InInterior && GRASS_IS_FAR(input) <= 0.5)
#					else
	if (!SharedData::InInterior)
#					endif
		dirFrontContactShadow = ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise,
			dot(faceNormal, SharedData::DirLightDirection.xyz));
#				endif  // SCREEN_SPACE_SHADOWS

	float canopyVisibility = GrassLighting::GetCanopyVisibility(input.VertexNormal.w);
	float dirClumpVisibility = canopyVisibility * (sphereNormal ? 1.0 : GrassLighting::GetClumpLightVisibility(clumpNormal, SharedData::DirLightDirection.xyz));
	dirDetailedShadow = ColorManagement::SceneColor::ScaleByLinear(dirDetailedShadow * dirFrontContactShadow, dirClumpVisibility);
	dirSoftShadow = ColorManagement::SceneColor::ScaleByLinear(dirSoftShadow, dirClumpVisibility);

	float wrap = saturate(SharedData::grassLightingSettings.PBRWrappedLightingAmount);
	DirectLightingOutput totalLighting = (DirectLightingOutput)0;
	DirectContext dirContext = CreateDirectLightingContext(normal, normal, vertexNormal, viewDirection, viewDirection,
		SharedData::DirLightDirection.xyz, SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow, dirSoftShadow);
	dirContext.frontTransmissionVisibility = dirFrontContactShadow;
	dirContext.lightDisk = LightDisk::DirectionalSource();
	DirectLightingOutput dirOutput;
	PBR::GetDirectLightInputThinSurface(dirOutput, dirContext, material, grassSurface, pbrDetail, wrap);
#				if defined(WETNESS_EFFECTS)
	dirOutput.transmission *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow, dirOutput.diffuse, dirOutput.specular, wetnessDirectSpecularColor, dirContext.lightDisk);
#				endif
	totalLighting.diffuse += dirOutput.diffuse;
	totalLighting.specular += dirOutput.specular;
	totalLighting.transmission += dirOutput.transmission;

#				if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;
	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
#					if defined(SCREEN_SPACE_SHADOWS)
			const float localContactVisibility = ScreenSpaceShadows::GetLocalContactShadow(input.HPosition.xy, viewPosition.z);
#					endif
			[loop] for (uint i = 0; i < lightCount; ++i)
			{
				LightLimitFix::Light light = LightLimitFix::lights[LightLimitFix::lightList[lightOffset + i]];
				float3 lightVector = light.positionWS.xyz - input.WorldPosition.xyz;
				float lightDist = length(lightVector);
				float attenuation = LightLimitFix::GetAttenuation(lightDist, light);
				if (attenuation < 1e-5)
					continue;

				float3 lightColor = Color::PointLight(light.color.xyz) * attenuation * light.fade;
				float lightShadow = 1.0;
				[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
					lightShadow = LightLimitFix::GetLocalShadow(LinearSampler, light.localShadowIndex, input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, float3(0.0, 0.0, 0.0), false, screenNoise);
				else if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
					lightShadow = shadowColor[light.shadowLightIndex];
#					if defined(SCREEN_SPACE_SHADOWS)
				if (!(light.lightFlags & LightLimitFix::LightFlags::ContactShadowExcluded))
					lightShadow *= localContactVisibility;
#					endif

				float3 lightDirection = lightVector / max(lightDist, EPSILON_DIVISION);
				lightShadow = ColorManagement::SceneColor::ScaleByLinear(lightShadow, canopyVisibility * (sphereNormal ? 1.0 : GrassLighting::GetClumpLightVisibility(clumpNormal, lightDirection)));

				DirectContext pointContext = CreateDirectLightingContext(normal, normal, vertexNormal, viewDirection, viewDirection,
					lightDirection, lightDirection, lightColor, lightShadow, lightShadow);
				DirectLightingOutput pointOutput;
				PBR::GetDirectLightInputThinSurface(pointOutput, pointContext, material, grassSurface, pbrDetail, wrap);
#					if defined(WETNESS_EFFECTS)
				pointOutput.transmission *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, lightDirection, lightColor, lightShadow, pointOutput.diffuse, pointOutput.specular, wetnessDirectSpecularColor);
#					endif

				totalLighting.diffuse += pointOutput.diffuse;
				totalLighting.specular += pointOutput.specular;
				totalLighting.transmission += pointOutput.transmission;
			}
		}
	}
#				endif

	IndirectLobeWeights indirectLobes;
	IndirectContext indirectContext = CreateIndirectLightingContext(normal, vertexNormal, viewDirection);
	PBR::GetIndirectLobeWeightsThinSurface(indirectLobes, indirectContext, material, grassSurface);
	indirectLobes.diffuse = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.diffuse, canopyVisibility);
	indirectLobes.specular = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.specular, canopyVisibility);
	indirectLobes.frontTransmission = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.frontTransmission, canopyVisibility);
	indirectLobes.backTransmission = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.backTransmission, canopyVisibility);

	float3 wetnessReflectance = 0;
#				if defined(WETNESS_EFFECTS)
	wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(indirectLobes.diffuse, indirectLobes.specular, wetnessState, viewDirection);
	indirectLobes.frontTransmission *= 1.0 - wetnessReflectance;
	indirectLobes.backTransmission *= 1.0 - wetnessReflectance;
#				endif

	float3 directColor = totalLighting.diffuse + totalLighting.transmission;
	float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));
#				if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal, input.WorldPosition.xyz);
#				endif
	directColor += indirectLobes.diffuse * directionalAmbientColor;
	float3 outputAlbedo = indirectLobes.diffuse;
	directionalAmbientColor *= outputAlbedo;
#				if defined(SKYLIGHTING)
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, input.WorldPosition.xyz, normal, vertexAO);
	[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, material.Thickness);
	Skylighting::ApplySkylighting(directColor, directionalAmbientColor, outputAlbedo, skylightingDiffuse);
	sh2 backSkylightingSH = skylightingSH;
	[branch] if (any(indirectLobes.backTransmission > 0.0f))
	{
		float unusedShadowVisibility;
		backSkylightingSH = Skylighting::Sample(input.WorldPosition.xyz, -normal, unusedShadowVisibility, false);
	}
#				endif

	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionWeight = side == 0 ? indirectLobes.frontTransmission : indirectLobes.backTransmission;
		[branch] if (any(transmissionWeight > 0.0f))
		{
			float3 transmissionNormal = side == 0 ? normal : -normal;
			float3 ambientColor = Color::Ambient(max(0, SharedData::GetAmbient(transmissionNormal)));
			float3 transmittedAmbientColor = GetThinSurfaceTransmissionLighting(ambientColor, transmissionWeight, transmissionNormal,
				input.WorldPosition.xyz, vertexAO, material.Thickness
#				if defined(SKYLIGHTING)
				,
				side == 0 ? skylightingSH : backSkylightingSH
#				endif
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
#				if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		if (SharedData::lightLimitFixSettings.LightsVisualisationMode < 2) {
			outputColor = Color::TurboColormap(0);
		} else {
			outputColor = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
		}
	}
#				endif

	float3 outputNormal = normal;
	float outputRoughness = material.Roughness;
#				if defined(WETNESS_EFFECTS)
	WetnessEffects::ApplySurfaceWetnessOutput(wetnessState, outputNormal, outputRoughness);
#				endif
	float3 normalVS = normalize(FrameBuffer::WorldToView(outputNormal, false));
	psout.Diffuse = float4(outputColor, 1);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(normalVS), 1 - outputRoughness, 1);
	psout.Albedo = float4(outputAlbedo, 1);
	psout.Specular = float4(totalLighting.specular + wetnessDirectSpecularColor * Color::PBRLightingScale, 1);
	psout.Reflectance = float4(indirectLobes.specular + wetnessReflectance, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(1.0 - vertexAO, 0, 0, 1);
#				if !defined(RENDER_DEPTH)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#					if defined(GRASS_LIGHTING)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#					endif
#				endif
	return psout;
#			endif
}
#		else
PS_OUTPUT GRASS_PIXEL_MAIN(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;
#			if defined(DCLF_PULLED)
	DCLFGrassPixelStatics(input);
#			endif

#			if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#			endif

#			if defined(DCLF_PULLED)
	// The vertex stage made the test, from the texel the bucket's row packs where a streamed texture has only coarser mips
	// (DCLFGrassPixelValues). It leaves True PBR grass out.
	bool complex = GRASS_IS_COMPLEX(input);
#			else
	// Exclude TruePBR textures from the atlas test to avoid false positives.
	const bool pbr = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassPBR) != 0;
#				ifdef GRASS_OPTIMIZATIONS
	bool complex = !pbr && input.IsComplex > 0.5;
	[branch] if (!pbr && input.IsComplex < 0.0)
#				else
	bool complex = false;
	[branch] if (!pbr)
#				endif
	{
		float x, y;
		TexBaseSampler.GetDimensions(x, y);
		float3 layoutTexel = TexBaseSampler.Load(int3(0, (int)y - 1, 0)).xyz;
		const float3 complexTest = layoutTexel * 2.0 - 1.0;
		// Reject diffuse texels that resemble unit normals but point below the surface.
		complex = complexTest.z > 0.0 && abs(length(complexTest) - 1.0) < SharedData::grassLightingSettings.ComplexGrassThreshold;
	}
#			endif

	const float2 diffuseScale = float2(1.0, complex ? 0.5 : 1.0);
	const float2 diffuseUV = float2(input.TexCoord.x, input.TexCoord.y * diffuseScale.y);
#			if defined(DCLF_TEX_FEEDBACK)
	DCLFGrassFeedback(GRASS_BUCKET(input), diffuseUV, diffuseScale, uint2(input.HPosition.xy));
#			endif
#			if defined(RENDER_DEPTH)
	const float baseAlpha = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, diffuseUV, diffuseScale).w;
	const float diffuseAlpha = input.Fade * baseAlpha;
	if ((diffuseAlpha - AlphaTestRefRS) < 0)
		discard;

#				ifdef GRASS_OPTIMIZATIONS
	// SV_POSITION.z already contains rasterized depth.
	psout.PS.xyz = input.HPosition.zzz;
#				else
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
#				endif
	psout.PS.w = diffuseAlpha;
#			else
#				if defined(DO_ALPHA_TEST)
	float diffuseAlpha = input.Color.w * GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, diffuseUV, diffuseScale).w;
	if ((diffuseAlpha - AlphaTestRefRS) < 0) {
		discard;
	}
#				endif

	float4 baseColor = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, diffuseUV, diffuseScale);
	baseColor.xyz = Color::Albedo(ColorManagement::DiffuseToWorking(baseColor.xyz));

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

#				ifdef GRASS_CULLED_INSTANCES
	// Keep the atlas selection above independent of the distant-detail cutoff.
	const bool complexDetail = complex && GRASS_IS_FAR(input) <= 0.5;
	float4 specColor = complexDetail ? GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, float2(input.TexCoord.x, 0.5 + input.TexCoord.y * 0.5), float2(1.0, 0.5)) : 1;
#				else
	float4 specColor = complex ? GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, float2(input.TexCoord.x, 0.5 + input.TexCoord.y * 0.5), float2(1.0, 0.5)) : 1;
#				endif

	psout.MotionVectors = MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1));

	float3 viewDirection = -normalize(input.WorldPosition.xyz);
	float3 vertexNormal = normalize(input.VertexNormal.xyz);

	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);

	float3 clumpNormal = normalize(input.ClumpNormal);
	float3 faceNormal = GRASS_FACE_NORMAL(input.WorldPosition.xyz, viewDirection, vertexNormal);
	const bool sphereNormal = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSphereNormal) != 0;
	const bool useClumpOcclusion = !sphereNormal && !complex;
	// Winding keeps sidedness constant across interpolated blade normals.
	if (!sphereNormal && !frontFace)
		vertexNormal = -vertexNormal;

	float3 normal = vertexNormal;
	float3x3 tbn = 0;

#				ifdef GRASS_CULLED_INSTANCES
	if (complexDetail)
#				else
	if (complex)
#				endif
	{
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

#				ifdef GRASS_CULLED_INSTANCES
	baseColor.xyz *= GetLODBrightness(GRASS_LOD_TIER(input));
#				endif

	float roughness = saturate(1.0 - specColor.w);

	const bool hasSubsurface = SharedData::grassLightingSettings.SubsurfaceScatteringAmount > 0.0;
	const float grassOpacity = 1.0 - 0.5 * saturate(SharedData::grassLightingSettings.SubsurfaceScatteringAmount);

	float3 vertexColor = ColorManagement::SRGBToWorking(input.Color.xyz);
	float vertexAO = ColorManagement::SRGBToWorking(max(max(input.Color.r, input.Color.g), input.Color.b));
	vertexColor /= max(vertexAO, EPSILON_DIVISION);

#				if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz;
	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, normal
#					if defined(SKYLIGHTING_SHADOW_VIS)
		,
		skylightingShadowVisibility
#					endif
	);
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal, vertexAO);
	if (complex && hasSubsurface)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, grassOpacity);
#				endif  // SKYLIGHTING

#				if defined(WETNESS_EFFECTS)
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewPosition.z);
	float waterHeight = SharedData::GetWaterData(input.WorldPosition.xyz).w;
	float3 wetnessWorldPosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
#					if defined(SKYLIGHTING)
	float wetnessOcclusion = saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1)));
#					else
	float wetnessOcclusion = 1.0;
#					endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessWorldPosition, wetnessWorldPosition, normal, vertexNormal, waterHeight, wetnessOcclusion, nearFactor, -1.0, 0.0, false, false);
#				endif

#				if defined(WETNESS_EFFECTS)
	float wetnessPorosity = 1.0;
	WetnessEffects::ApplySurfaceWetnessAlbedo(baseColor.xyz, wetnessState, wetnessPorosity);
#				endif

	float3 dirLightColor = Color::DirectionalLight(SharedData::DirLightColor.xyz);
	float3 dirLightColorMultiplier = 1;

#				if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		dirLightColor *= ExponentialHeightFog::GetSunlightFogAttenuation(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
	}
#				endif

#				if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		dirLightColorMultiplier *= PhysSky::SampleDirLightTr(SampShadowMaskSampler);
		dirLightColorMultiplier *= PhysSky::GetDirlightTransmittance(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz, SampPhysicalSkyWrapSampler, true);
	}
#				endif

	float dirNdotL = dot(normal, SharedData::DirLightDirection.xyz);
	const float2 lightDisk = LightDisk::DirectionalSource();

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

	if (!SharedData::InInterior)
		dirLightColor *= ShadowSampling::GetWorldShadow(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
#				if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(SharedData::GetWaterData(input.WorldPosition.xyz), input.WorldPosition.xyz, input.HPosition.xy);
#				endif

	float dirShadow = SharedData::InInterior ? 1.0 : shadowColor.x;
	float dirFrontContactShadow = 1.0;
	float2 dirTransmissionShadow = dirShadow;

#				if defined(SCREEN_SPACE_SHADOWS)
#					ifdef GRASS_CULLED_INSTANCES
	if (!SharedData::InInterior && GRASS_IS_FAR(input) <= 0.5)
#					else
	if (!SharedData::InInterior)
#					endif
		dirFrontContactShadow = ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise,
			dot(faceNormal, SharedData::DirLightDirection.xyz));
#				endif  // SCREEN_SPACE_SHADOWS

	float3 diffuseColor = 0;
	float3 specularColor = 0;

	float3 lightsDiffuseColor = 0;
	float3 lightsSpecularColor = 0;
#				if defined(WETNESS_EFFECTS)
	float3 wetnessDirectSpecularColor = 0;
#				endif

	dirLightColor *= dirLightColorMultiplier;

#				if defined(SKYLIGHTING)
	dirTransmissionShadow = SharedData::InInterior ? 1.0 : skylightingShadowVisibility;
	sh2 backSkylightingSH = skylightingSH;
	[branch] if (hasSubsurface && SharedData::grassLightingSettings.SubsurfaceBalance > 0.0)
	{
		backSkylightingSH = Skylighting::Sample(positionMSSkylight, -normal, dirTransmissionShadow.y);
	}
#				endif  // SKYLIGHTING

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
#				ifdef GRASS_CULLED_INSTANCES
	if (complexDetail)
#				else
	if (complex)
#				endif
		dirSpecularColor = dirDetailedShadow * GrassLighting::GetLightSpecularInput(SharedData::DirLightDirection.xyz, viewDirection, specularNormal, dirLightColor, SharedData::grassLightingSettings.Glossiness, lightDisk) * Color::BRDFScale;
#				if defined(WETNESS_EFFECTS)
	transmissionRadiance *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow * Color::PBRLightingCompensation * Color::PBRLightingScale, dirDiffuseColor, dirSpecularColor, wetnessDirectSpecularColor, lightDisk);
#				endif
	lightsDiffuseColor = dirDiffuseColor;
	lightsSpecularColor += dirSpecularColor;

#				if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;

			[loop] for (uint i = 0; i < lightCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
				LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];

				float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
				float lightDist = length(lightDirection);

				float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
				if (intensityMultiplier < 1e-5)
					continue;

				float3 lightColor = Color::PointLight(light.color.xyz) * intensityMultiplier * light.fade;
				float lightShadow = 1.0;

				float shadowComponent = 1.0;
				[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
				{
					shadowComponent = LightLimitFix::GetLocalShadow(LinearSampler, light.localShadowIndex, input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, float3(0.0, 0.0, 0.0), false, screenNoise);
					lightShadow *= shadowComponent;
				}
				else if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
				{
					shadowComponent = shadowColor[light.shadowLightIndex];
					lightShadow *= shadowComponent;
				}

				float3 normalizedLightDirection = normalize(lightDirection);

				float3 pointLightColor = lightColor;
				lightShadow = ColorManagement::SceneColor::ScaleByLinear(lightShadow, canopyVisibility * (useClumpOcclusion ? GrassLighting::GetClumpLightVisibility(clumpNormal, normalizedLightDirection) : 1.0));
				lightColor *= lightShadow;

				float NdotL = dot(normal, normalizedLightDirection);
				float3 lightDiffuseColor, lightTransmissionColor;
				PBR::GetThinSurfaceDirectScattering(reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo, shineThroughAlbedo, grassOpacity, lightColor * Color::BRDFScale,
					NdotL, 0.0, 1.0, 1.0, lightDiffuseColor, lightTransmissionColor);
				float3 lightSpecularColor = 0;

#					ifdef GRASS_CULLED_INSTANCES
				if (complexDetail)
#					else
				if (complex)
#					endif
					lightSpecularColor = GrassLighting::GetLightSpecularInput(normalizedLightDirection, viewDirection, specularNormal, lightColor, SharedData::grassLightingSettings.Glossiness) * Color::BRDFScale;
#					if defined(WETNESS_EFFECTS)
				lightTransmissionColor *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, normalizedLightDirection, pointLightColor, lightShadow * Color::PBRLightingCompensation * Color::PBRLightingScale, lightDiffuseColor, lightSpecularColor, wetnessDirectSpecularColor);
#					endif
				transmissionRadiance += lightTransmissionColor;
				lightsDiffuseColor += lightDiffuseColor;
				lightsSpecularColor += lightSpecularColor;
			}
		}
	}
#				endif  // LIGHT_LIMIT_FIX

	diffuseColor += lightsDiffuseColor;

	float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));

#				if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal, input.WorldPosition.xyz);
#				endif

	float3 reflectance = 0;
	float3 diffuseLobeWeight = reflectionAlbedo;
#				if defined(WETNESS_EFFECTS)
	float3 wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(diffuseLobeWeight, reflectance, wetnessState, viewDirection);
	frontTransmissionAlbedo *= 1.0 - wetnessReflectance;
	backTransmissionAlbedo *= 1.0 - wetnessReflectance;
#				endif

	directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor * diffuseLobeWeight, canopyVisibility);
	diffuseColor += directionalAmbientColor;

#				if defined(SKYLIGHTING)
	Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, diffuseLobeWeight, skylightingDiffuse);
#				endif

	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionAlbedo = ColorManagement::SceneColor::ScaleByLinear(side == 0 ? frontTransmissionAlbedo : backTransmissionAlbedo, canopyVisibility);
		[branch] if (any(transmissionAlbedo > 0.0))
		{
			float3 transmissionNormal = side == 0 ? normal : -normal;
			float3 ambientColor = Color::Ambient(max(0, SharedData::GetAmbient(transmissionNormal)));
			float3 transmittedAmbientColor = GetThinSurfaceTransmissionLighting(ambientColor, transmissionAlbedo, transmissionNormal,
				input.WorldPosition.xyz, vertexAO, complex ? grassOpacity : 1.0
#				if defined(SKYLIGHTING)
				,
				side == 0 ? skylightingSH : backSkylightingSH
#				endif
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
#				if defined(WETNESS_EFFECTS)
	specularColor += wetnessDirectSpecularColor;
#				endif

#				if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 0) {
			diffuseColor.xyz = Color::TurboColormap(0);
		} else if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 1) {
			diffuseColor.xyz = Color::TurboColormap(0);
		} else {
			diffuseColor.xyz = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
		}
	} else {
		psout.Diffuse = float4(diffuseColor, 1);
	}
#				else
	psout.Diffuse.xyz = FogNearColor.w * diffuseColor;
#				endif

	float3 outputNormal = normal;
	float outputRoughness = roughness;
#				if defined(WETNESS_EFFECTS)
	WetnessEffects::ApplySurfaceWetnessOutput(wetnessState, outputNormal, outputRoughness);
#				endif
	float3 normalVS = normalize(FrameBuffer::WorldToView(outputNormal, false));
#				if defined(WETNESS_EFFECTS)
	psout.Reflectance = float4(reflectance + wetnessReflectance, 1);
#				else
	psout.Reflectance = float4(reflectance, 1);
#				endif
	psout.Albedo = float4(diffuseLobeWeight, 1);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(normalVS), 1.0 - outputRoughness, 1);

	psout.Specular = float4(specularColor, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(1.0 - vertexAO, 0, 0, 0);
#			endif
#			if !defined(RENDER_DEPTH)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#				if defined(GRASS_LIGHTING)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#				endif
#			endif
	return psout;
}
#		endif  // TRUE_PBR
#	else
PS_OUTPUT GRASS_PIXEL_MAIN(PS_INPUT input)
{
	PS_OUTPUT psout;
#		if defined(DCLF_PULLED)
	DCLFGrassPixelStatics(input);
#		endif
#		if defined(DCLF_TEX_FEEDBACK)
	DCLFGrassFeedback(GRASS_BUCKET(input), input.TexCoord.xy, 1.0, uint2(input.HPosition.xy));
#		endif

#		if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#		endif

#		if defined(RENDER_DEPTH)
	const float baseAlpha = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, input.TexCoord.xy, 1.0).w;
	const float diffuseAlpha = input.Fade * baseAlpha;
	if ((diffuseAlpha - AlphaTestRefRS) < 0) {
		discard;
	}

#			ifdef GRASS_OPTIMIZATIONS
	psout.PS.xyz = input.HPosition.zzz;
#			else
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
#			endif
	psout.PS.w = diffuseAlpha;
#		else
#			if defined(DO_ALPHA_TEST)
	const float diffuseAlpha = input.Color.w * GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, input.TexCoord.xy, 1.0).w;
	if ((diffuseAlpha - AlphaTestRefRS) < 0)
		discard;
#			endif

	float4 baseColor = GRASS_SAMPLE(TexBaseSampler, SampBaseSampler, input.TexCoord.xy, 1.0);
	baseColor.xyz = Color::Albedo(ColorManagement::DiffuseToWorking(baseColor.xyz));

#			ifdef GRASS_CULLED_INSTANCES
	baseColor.xyz *= GetLODBrightness(GRASS_LOD_TIER(input));
#			endif

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

	// Vanilla grass uses the draw's sun color without the shared weather sunlight scale.
	float3 sunColor = DirLightColor;
#			if defined(ENABLE_LL)
	sunColor = SharedData::DirLightColor.xyz;
#			elif defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		sunColor = SharedData::DirLightColor.xyz;
#			endif
	float3 dirLightColor = Color::DirectionalLight(sunColor);

#			if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
		dirLightColor *= ExponentialHeightFog::GetSunlightFogAttenuation(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
#			endif
#			if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		dirLightColor *= PhysSky::SampleDirLightTr(SampShadowMaskSampler);
		dirLightColor *= PhysSky::GetDirlightTransmittance(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz, SampPhysicalSkyWrapSampler, true);
	}
#			endif
	if (!SharedData::InInterior)
		dirLightColor *= ShadowSampling::GetWorldShadow(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
#			if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(SharedData::GetWaterData(input.WorldPosition.xyz), input.WorldPosition.xyz, input.HPosition.xy);
#			endif

	float dirDetailedShadow = 1.0;

	if (!SharedData::InInterior)
		dirDetailedShadow = shadowColor.x;

#			if defined(SCREEN_SPACE_SHADOWS)
#				ifdef GRASS_CULLED_INSTANCES
	if (!SharedData::InInterior && GRASS_IS_FAR(input) <= 0.5)
#				else
	if (!SharedData::InInterior)
#				endif
		dirDetailedShadow *= ScreenSpaceShadows::GetScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise);
#			endif  // SCREEN_SPACE_SHADOWS

	float3 diffuseColor = dirLightColor * dirDetailedShadow * LightDisk::DiffuseCosine(input.DirLightAngle, LightDisk::DirectionalSource());

#			if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;

			[loop] for (uint i = 0; i < lightCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
				LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];

				float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
				float lightDist = length(lightDirection);

				float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
				if (intensityMultiplier < 1e-5)
					continue;

				float3 lightColor = Color::PointLight(light.color.xyz) * intensityMultiplier * light.fade;

				float lightShadow = 1.0;

				float shadowComponent = 1.0;
				[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
				{
					shadowComponent = LightLimitFix::GetLocalShadow(LinearSampler, light.localShadowIndex, input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, float3(0.0, 0.0, 0.0), false, screenNoise);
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
#			endif  // LIGHT_LIMIT_FIX

#			if defined(DCLF_GRASS_RESOLVE)
	float3 ddx = mul((float3x3)FrameBuffer::CameraView, DCLFGrassPositionDdx);
	float3 ddy = mul((float3x3)FrameBuffer::CameraView, DCLFGrassPositionDdy);
#			elif defined(GRASS_CULLED_INSTANCES)
	float3 ddx = ddx_coarse(viewPosition);
	float3 ddy = ddy_coarse(viewPosition);
#			else
	float3 ddx = ddx_coarse(input.ViewSpacePosition);
	float3 ddy = ddy_coarse(input.ViewSpacePosition);
#			endif
	float3 normalVS = -normalize(cross(ddx, ddy));
	float3 normal = normalize(FrameBuffer::ViewToWorld(normalVS, false));

	float3 vertexColor = ColorManagement::SRGBToWorking(input.Color.xyz);

#			if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz;
	// Keep the probe bias in the upper hemisphere for downward-facing leaves.
	float3 probeNormal = float3(normal.xy, abs(normal.z));
	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, probeNormal
#				if defined(SKYLIGHTING_SHADOW_VIS)
		,
		skylightingShadowVisibility, false
#				endif
	);
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal);
#			endif  // SKYLIGHTING

	float3 directionalAmbientColor = Color::Ambient(max(0, AmbientColor.xyz));

#			if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal, input.WorldPosition.xyz);
#			endif

	float3 albedo = baseColor.xyz * vertexColor;

	diffuseColor = diffuseColor * Color::BRDFScale + directionalAmbientColor;

	diffuseColor *= albedo;
	directionalAmbientColor *= albedo;

#			if defined(SKYLIGHTING)
	Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, albedo, skylightingDiffuse);
#			endif

	psout.Diffuse.xyz = FogNearColor.w * diffuseColor;

	psout.Diffuse.w = 1;

#			if !defined(DEFERRED) && defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		const bool inReflection = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) != 0;
		const float3 physSkyViewDir = normalize(input.WorldPosition.xyz);
		if (inReflection)
			psout.Diffuse.xyz = PhysSky::CompositeAerialPerspectiveReflection(psout.Diffuse.xyz, physSkyViewDir, length(input.WorldPosition.xyz), SampColorSampler);
		else
			psout.Diffuse.xyz = PhysSky::CompositeAerialPerspective(psout.Diffuse.xyz, physSkyViewDir, input.Position.xy, screenUV, length(input.WorldPosition.xyz), SampColorSampler);
	}
#			endif

	psout.MotionVectors = MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1));
	psout.Normal.xy = GBuffer::EncodeNormal(normalVS);
	psout.Normal.zw = 0;

	psout.Albedo = float4(albedo, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(0, 0, 0, 0);
#		endif

#		if !defined(RENDER_DEPTH)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#			if defined(GRASS_LIGHTING)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#			endif
#		endif
	return psout;
}
#	endif

#	if defined(DCLF_GRASS_RESOLVE)
// The weights of the triangle's vertices at a pixel position, perspective-correct: the homogeneous edge functions of its clip vertices, so a
// triangle that crosses the near plane needs no clipping.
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
#		define GRASS_INTERPOLATE(a_member, a_weights) (corner[0].a_member + (a_weights).y * (corner[1].a_member - corner[0].a_member) + (a_weights).z * (corner[2].a_member - corner[0].a_member))

PS_OUTPUT main(float4 a_position : SV_Position)
{
	const int3 pixel = int3(a_position.xy, 0);
	Texture2D<uint2> ids = ResourceDescriptorHeap[DCLFGrassIds];
	const uint2 id = ids.Load(pixel);
	[branch] if (id.x == 0)
	{
		discard;
		return (PS_OUTPUT)0;
	}
	const uint index = id.x - 1;
	const DCLFGrassInstance instance = DCLFGrassInstanceAt(index);
	const uint bucket = DeviceLoad(uint, DeviceRefAdd(instance.shape, 12), 4);
	const uint flags = DeviceLoad(uint, DeviceRefAdd(DCLFGrassTable(kDCLFGrassBuckets), bucket * kDCLFGrassBucketStride + kDCLFGrassBucketFlags), 4);
	// Each program shades its own buckets.
	[branch] if (((flags & kDCLFGrassBucketTruePbr) != 0) != (DCLFGrassProgram != 0))
	{
		discard;
		return (PS_OUTPUT)0;
	}
	DCLFGrassStatics(bucket);
	const uint meshSlot = DeviceLoad(uint, DeviceRefAdd(DCLFGrassBucketRow, 4 * (instance.frame.w & kDCLFGrassTierMask)), 4);
	const DeviceRef mesh = DeviceRefAdd(DCLFGrassTable(kDCLFGrassMeshes), kDCLFGrassMeshStride * meshSlot);
	const DeviceRef vertices = DeviceLoad(uint2, mesh, 8);
	const uint4 meshLayout = DeviceLoad(uint4, DeviceRefAdd(mesh, 16), 8);
	// The triangle's three R16 indices, in the two words that hold them.
	const uint2 range = DeviceLoad(uint2, DeviceRefAdd(mesh, 32), 8);
	const DCLFGrassLeads leads = DCLFGrassLeadsOf(range, meshLayout.z);
	const uint firstIndex = range.x + 3 * (DCLFGrassLeadWord(leads, id.y) & 0xFFFFu);
	const uint2 words = DeviceLoad(uint2, DeviceRefAdd(DCLFGrassTable(kDCLFGrassIndexArena), (firstIndex >> 1) * 4), 4);
	const uint3 corners = (firstIndex & 1) != 0 ? uint3(words.x >> 16, words.y & 0xFFFFu, words.y >> 16) : uint3(words.x & 0xFFFFu, words.x >> 16, words.y & 0xFFFFu);

	VS_INPUT vertexInput;
	DCLFGrassInstanceData(index, vertexInput);
	VS_OUTPUT corner[3];
	float4 clip[3];
	[unroll] for (uint c = 0; c < 3; ++c)
	{
		DCLFGrassMeshVertex(vertices, meshLayout, DCLFGrassVertexOf(leads, corners[c]), vertexInput);
		corner[c] = DCLFGrassVertex(vertexInput, instance.origin, instance.frame, bucket);
		clip[c] = corner[c].HPosition;
	}

	const float3 edges = DCLFGrassEdges(clip, a_position.xy);
	const float3 weights = DCLFGrassWeights(edges);
	// The derivatives a 2x2 quad of the triangle's own draw would have: the differences from the quad's top left pixel.
	const float2 quad = float2(pixel.xy & ~1) + 0.5;
	const float3 weights00 = DCLFGrassWeights(DCLFGrassEdges(clip, quad));
	const float3 weights10 = DCLFGrassWeights(DCLFGrassEdges(clip, quad + float2(1, 0)));
	const float3 weights01 = DCLFGrassWeights(DCLFGrassEdges(clip, quad + float2(0, 1)));

	// The ID is stale when something drew over the grass after its own draw: the triangle's depth is then not the pixel's. The rasterizer
	// snaps vertices to 1/256 of a pixel, which moves the depth by that much of its slope. The test allows 1/16 of a pixel, and a few
	// steps of the depth format. What it lets through is drawn over by the pixel's owner.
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
	input.Bucket |= DCLFGrassPixelValues().w ? kDCLFGrassPackedComplex : 0u;

	const float3 weightsDdx = weights10 - weights00, weightsDdy = weights01 - weights00;
	DCLFGrassUvDdx = weightsDdx.y * (corner[1].TexCoord - corner[0].TexCoord) + weightsDdx.z * (corner[2].TexCoord - corner[0].TexCoord);
	DCLFGrassUvDdy = weightsDdy.y * (corner[1].TexCoord - corner[0].TexCoord) + weightsDdy.z * (corner[2].TexCoord - corner[0].TexCoord);
	DCLFGrassPositionDdx = weightsDdx.y * (corner[1].WorldPosition - corner[0].WorldPosition) + weightsDdx.z * (corner[2].WorldPosition - corner[0].WorldPosition);
	DCLFGrassPositionDdy = weightsDdy.y * (corner[1].WorldPosition - corner[0].WorldPosition) + weightsDdy.z * (corner[2].WorldPosition - corner[0].WorldPosition);
	DCLFGrassMipScale = exp2(SharedData::MipBias);
	DCLFGrassBiasedUvDdx = DCLFGrassUvDdx * DCLFGrassMipScale;
	DCLFGrassBiasedUvDdy = DCLFGrassUvDdy * DCLFGrassMipScale;
#		ifdef GRASS_LIGHTING
	// The triangle's winding on the screen, from the determinant of its clip vertices.
	return DCLFGrassShade(input, (dot(edges, clipW) > 0.0) == (DCLFGrassFrontCCW != 0));
#		else
	return DCLFGrassShade(input);
#		endif
}
#	endif  // DCLF_GRASS_RESOLVE

#endif  // PSHADER
