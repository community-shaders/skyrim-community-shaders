// Drawn by EnginePorts/ImageSpace, with the FrameBuffer the engine's draw had bound. The ripple maker draws its own geometry, which its
// vertex stage pulls by the device address the port writes into the latch's PerFrame words.
#define ORG_SHARED_CONSTANTS
#if !defined(RIPPLE_MAKER_WADING)
#	define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#endif
#include "Common/DCLFVertexPull.hlsli"
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#if defined(TEXCOORD_OFFSET)
#	define ISWATERDISPLACEMENT_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, DisplaySamplerTex, 0) X(SAMPLER, SamplerState, DisplaySamplerSampler, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
#elif defined(HEIGHTMAP_WADING)
#	define ISWATERDISPLACEMENT_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, HeightMapTex, 0) X(SAMPLER, SamplerState, HeightMapSampler, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
#else
#	define ISWATERDISPLACEMENT_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
#endif
ORG_PUSH_BLOCK(ISWATERDISPLACEMENT_ORG_RESOURCES(ORG_HANDLE))
ISWATERDISPLACEMENT_ORG_RESOURCES(ORG_RESOURCE)

struct VS_INPUT
{
	float4 Position: POSITION0;
	float2 TexCoord: TEXCOORD0;
};

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float2 TexCoord: TEXCOORD0;
};

#if defined(VSHADER)
// One draw makes every ripple of a step, the quad's six indices once each.
static const uint RippleIndices = 6;

// The ripple's geometry (StartSteps.cpp, StageGeometry): FrameSrv and FrameOffset the vertex buffer's view ref, FrameSize and Source the
// 16-bit index buffer's, Padding the vertex stride (low 16 bits) and the first index (high 16 bits). The position is the vertex's
// first attribute, four floats.
VS_INPUT PullRippleVertex(uint a_vertexID)
{
	const DeviceRef vertices = DeviceRef(PerGeometryAt.FrameSrv, PerGeometryAt.FrameOffset);
	const DeviceRef indices = DeviceRef(PerGeometryAt.FrameSize, PerGeometryAt.Source);
	const uint stride = PerGeometryAt.Padding & 0xFFFF;
	const uint indexNumber = (PerGeometryAt.Padding >> 16) + a_vertexID;
	const uint index = DCLFPullIndex16(indices, indexNumber);
	VS_INPUT input;
	input.Position = asfloat(DeviceLoad(uint4, DeviceRefAdd(vertices, index * stride)));
	input.TexCoord = 0.0.xx;
	return input;
}

VS_OUTPUT main(uint a_vertexID : SV_VertexID)
{
	const VS_INPUT input = PullRippleVertex(a_vertexID % RippleIndices);
	VS_OUTPUT vsout;
	vsout.Position = float4(input.Position.xyz, 1);
	// The two rows of the 2D affine transform that places the ripple's quad (PerGeometry c1 and c2, then two more a ripple).
	const uint firstRow = 1 + a_vertexID / RippleIndices * 2;
	const float4 TranslationMatrix0 = OrgEngineRow(PerGeometryAt, firstRow);
	const float4 TranslationMatrix1 = OrgEngineRow(PerGeometryAt, firstRow + 1);
	vsout.Position.x = dot(float3(input.Position.xy, 1), TranslationMatrix0.xyz);
	vsout.Position.y = dot(float3(input.Position.xy, 1), TranslationMatrix1.xyz);
	vsout.TexCoord = input.TexCoord.xy;
	return vsout;
}
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
static float2 TextureOffset = OrgEngineRow(PerGeometryAt, 0).zw;
static float4 WadingVars = OrgEngineRow(PerGeometryAt, 2);

#	if defined(HEIGHTMAP_WADING)
// Vanilla's vertex shader makes these; the graph's fullscreen triangle writes TEXCOORD0 only.
#		define HEIGHTMAP_TEXCOORD1(input) ((input).TexCoord + float2(-0.0009765625, -0.0009765625))
#		define HEIGHTMAP_TEXCOORD2(input) ((input).TexCoord + float2(-0.0009765625, 0.0009765625))
#		define HEIGHTMAP_TEXCOORD3(input) ((input).TexCoord + float2(0.0009765625, -0.0009765625))
#		define HEIGHTMAP_TEXCOORD4(input) ((input).TexCoord + float2(0.0009765625, 0.0009765625))
float4 GetHeight(PS_INPUT input, uniform float3 Vars)
{
	float2 height = HeightMapTex.Sample(HeightMapSampler, input.TexCoord).xy;
	float heightLB = HeightMapTex.Sample(HeightMapSampler, HEIGHTMAP_TEXCOORD1(input)).x;
	float heightLT = HeightMapTex.Sample(HeightMapSampler, HEIGHTMAP_TEXCOORD2(input)).x;
	float heightRB = HeightMapTex.Sample(HeightMapSampler, HEIGHTMAP_TEXCOORD3(input)).x;
	float heightRT = HeightMapTex.Sample(HeightMapSampler, HEIGHTMAP_TEXCOORD4(input)).x;

	float heightDispersion = -height.x * 4 + (heightLB + heightLT + heightRB + heightRT);
	float tmp1 = Vars.x * heightDispersion + (height.y - 0.5);
	float heightLR = heightLB + heightLT - heightRB - heightRT;
	float heightBT = heightLB - heightLT + heightRB - heightRT;
	return 0.5 + float4(max(-1, Vars.z * float2(Vars.y * tmp1 + (height.x - 0.5), tmp1)), 0.5 * float2(heightLR, heightBT));
}
#	endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

#	if defined(CLEAR_SIMULATION)
	psout.Color = 0.5;
#	elif defined(RIPPLE_MAKER_WADING)
	psout.Color = float4(1, 0.5, 0.5, 0.5);
#	elif defined(TEXCOORD_OFFSET)
	float lerpFactor = saturate(10 * (-0.4 + length(input.TexCoord - 0.5)));
	float4 displayColor = DisplaySamplerTex.Sample(DisplaySamplerSampler, TextureOffset + input.TexCoord);
	psout.Color.xy = displayColor.xy;
	psout.Color.zw = lerp(displayColor.zw, 0.5, lerpFactor);
#	elif defined(HEIGHTMAP_WADING)
	psout.Color = GetHeight(input, WadingVars.xyz);
#	endif

	return psout;
}
#endif
