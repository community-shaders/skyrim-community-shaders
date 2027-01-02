// The menu's texture viewer: one mip and slice of a texture, nearest texel or filtered, onto a tile of the image ImGui draws (TextureViewer.cpp).
// ARRAY, VOLUME, CUBE: what the source is, or a 2D texture without them.
// INTEGER: for an integer format.

#include "Common/Color.hlsli"
#include "Common/OrgResources.hlsli"
#include "TextureViewerConstants.hlsli"

#if defined(INTEGER)
#	define TEXEL uint4
#else
#	define TEXEL float4
#endif

#if defined(CUBE)
#	define SOURCE TextureCube<float4>
#elif defined(VOLUME)
#	define SOURCE Texture3D<TEXEL>
#elif defined(ARRAY)
#	define SOURCE Texture2DArray<TEXEL>
#else
#	define SOURCE Texture2D<TEXEL>
#endif

#define TEXTURE_VIEWER_RESOURCES(X)              \
	X(SRV, SOURCE, SourceTexture, 0)             \
	X(UAV, RWTexture2D<unorm float4>, Output, 0) \
	X(SAMPLER, SamplerState, LinearSampler, 0)   \
	X(LATCH, ViewConstants, View, 0)
ORG_PUSH_BLOCK(TEXTURE_VIEWER_RESOURCES(ORG_HANDLE))
TEXTURE_VIEWER_RESOURCES(ORG_RESOURCE)

#if defined(CUBE)
float3 FaceDirection(uint face, float2 at)
{
	switch (face) {
	case 0:
		return float3(1, -at.y, -at.x);
	case 1:
		return float3(-1, -at.y, at.x);
	case 2:
		return float3(at.x, 1, at.y);
	case 3:
		return float3(at.x, -1, -at.y);
	case 4:
		return float3(at.x, -at.y, 1);
	default:
		return float3(-at.x, -at.y, -1);
	}
}
#endif

[numthreads(8, 8, 1)] void main(uint2 tid : SV_DispatchThreadID) {
	if (any(tid >= View.Tile.yz))
		return;
	const float2 uv = (float2(tid) + 0.5) / float2(View.Tile.yz);
	const uint mip = View.Source.x;
	const uint slice = View.Source.y;
#if defined(CUBE)
	float4 value = SourceTexture.SampleLevel(LinearSampler, FaceDirection(slice, uv * 2 - 1), mip);
#else
	uint levels;
	uint3 size = 1;
#	if defined(VOLUME) || defined(ARRAY)
	SourceTexture.GetDimensions(mip, size.x, size.y, size.z, levels);
#	else
	SourceTexture.GetDimensions(mip, size.x, size.y, levels);
#	endif
	const uint2 texel = min(uint2(uv * float2(size.xy)), size.xy - 1);
#	if defined(VOLUME) || defined(ARRAY)
	float4 value = float4(SourceTexture.Load(int4(texel, slice, mip)));
#	else
	float4 value = float4(SourceTexture.Load(int3(texel, mip)));
#		if !defined(INTEGER)
	if (View.Tile.w != 0)
		value = SourceTexture.SampleLevel(LinearSampler, uv, mip);
#		endif
#	endif
#endif
	if (View.Source.w != 0)
		value.yzw /= max(value.x, 1e-6);
	// Back to the SDR picture the HDR composite was made from, its paper white shown white (HDROutputCS.hlsl).
	if (View.Range.z > 0)
		value.rgb = TransferFunctions::LinearToGamma22(max(0.0, Color::BT2020ToBT709(Color::pq::Decode(saturate(value.rgb), View.Range.z))));
	const float3 color = View.Source.z == 0 ? value.rgb : value[min(View.Source.z - 1, 3u)].xxx;
	const float3 shown = saturate((color - View.Range.x) / max(View.Range.y - View.Range.x, 1e-6));
	Output[uint2(tid.x + View.Tile.x, tid.y)] = float4(shown, 1);
}
