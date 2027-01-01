// DCLF's blood splatter family.
#include "Common/OrgResources.hlsli"

struct BloodSplatterOrgDraw
{
	float4 WorldViewProjRows[4];  // VS b2 c0-c3, row_major there
	float4 LightLoc;              // VS b2 c4
	float4 Ctrl;                  // VS b2 c5: x
	float4 Alpha;                 // PS b2 c0: x
	uint4 Textures;               // t0-t3 heap indices
	uint4 Samplers;               // s0-s3 sampler heap indices
	uint2 VertexAddress;
	uint2 IndexAddress;
	uint2 VertexLayout;
	uint VertexStride;
	uint FirstIndex;
};

#define BLOOD_SPLATTER_ORG_RESOURCES(X) \
	X(LATCH, BloodSplatterOrgDraw, BloodDraw, 2)
ORG_PUSH_BLOCK(BLOOD_SPLATTER_ORG_RESOURCES(ORG_HANDLE))
BLOOD_SPLATTER_ORG_RESOURCES(ORG_RESOURCE)

struct VS_INPUT
{
	float4 Position: POSITION0;
	float2 TexCoord: TEXCOORD0;
};

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float3 TexCoordColor: TEXCOORD0;

#if defined(SPLATTER)
	float2 TexCoordAlpha: TEXCOORD1;
#endif
};

#ifdef VSHADER
static float4x4 WorldViewProj = float4x4(BloodDraw.WorldViewProjRows[0], BloodDraw.WorldViewProjRows[1], BloodDraw.WorldViewProjRows[2], BloodDraw.WorldViewProjRows[3]);
static float4 LightLoc = BloodDraw.LightLoc;
static float Ctrl = BloodDraw.Ctrl.x;  // fBloodSplatterFlareOffsetScale

VS_OUTPUT BloodSplatterVertex(VS_INPUT input)
{
	VS_OUTPUT vsout;

	float4 projectedPosition = mul(WorldViewProj, float4(input.Position.xy, 0.0, 1.0));
	float2 lightOffset = (-LightLoc.xy + projectedPosition.xy) * LightLoc.ww;

#	if defined(SPLATTER)
	vsout.TexCoordAlpha = -(lightOffset.xy * float2(-0.5, 0.5)) + input.TexCoord;
#	elif defined(FLARE)
	projectedPosition.xy += lightOffset * Ctrl.xx;
#	endif

	vsout.Position = projectedPosition;
	vsout.TexCoordColor = float3(input.TexCoord, input.Position.z);

	return vsout;
}

#	define DCLF_PULLED_VERTICES
#	include "Common/DCLFVertexPull.hlsli"

VS_OUTPUT main(uint a_vertexID : SV_VertexID)
{
	DCLFDrawVertexLayout = BloodDraw.VertexLayout;
	const uint index = DCLFPullIndex16(BloodDraw.IndexAddress, BloodDraw.FirstIndex + a_vertexID);
	DCLFStream first = { BloodDraw.VertexAddress, BloodDraw.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(index, first, second);

	VS_INPUT input;
	input.Position = DCLFPullPosition(first, second);
	input.TexCoord = DCLFPullHalf2(1, first, second);
	return BloodSplatterVertex(input);
}
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#ifdef PSHADER
static SamplerState SampBloodColor = SamplerDescriptorHeap[BloodDraw.Samplers.x];
static SamplerState SampBloodAlpha = SamplerDescriptorHeap[BloodDraw.Samplers.y];
static SamplerState SampFlareColor = SamplerDescriptorHeap[BloodDraw.Samplers.z];
static SamplerState SampFlareHDR = SamplerDescriptorHeap[BloodDraw.Samplers.w];

static Texture2D<float4> TexBloodColor = ResourceDescriptorHeap[BloodDraw.Textures.x];
static Texture2D<float4> TexBloodAlpha = ResourceDescriptorHeap[BloodDraw.Textures.y];
static Texture2D<float4> TexFlareColor = ResourceDescriptorHeap[BloodDraw.Textures.z];
static Texture2D<float4> TexFlareHDR = ResourceDescriptorHeap[BloodDraw.Textures.w];

static float Alpha = BloodDraw.Alpha.x;

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

#	if defined(SPLATTER)
	float3 bloodAplha = TexBloodAlpha.Sample(SampBloodAlpha, input.TexCoordAlpha.xy).xyz;
	float4 bloodColor = TexBloodColor.Sample(SampBloodColor, input.TexCoordColor.xy).xyzw;

	float colorMul = bloodColor.w * (Alpha * input.TexCoordColor.z);
	float3 adjustedBloodColor = colorMul * (bloodColor.xyz - 1.0.xxx) + 1.0.xxx;
	float3 adjustedBloodAlpha = colorMul * (-adjustedBloodColor.xyz + bloodAplha);

	psout.Color = float4(adjustedBloodAlpha + adjustedBloodColor, 1.0);
#	elif defined(FLARE)
	float flareMult = TexFlareColor.Sample(SampFlareColor, input.TexCoordColor.xy).x;
	float4 colorHDR = TexFlareHDR.Sample(SampFlareHDR, input.TexCoordColor.xy).xyzw;

	psout.Color = (colorHDR * flareMult) * Alpha;
#	endif

	return psout;
}
#endif
