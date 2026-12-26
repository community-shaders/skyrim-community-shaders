#include "Common/ColorManagement.hlsli"
#include "RTGI/Bake.hlsli"

// Writes a mesh's albedo to its vertices, so that a ray needs no texture where it hits

float4 UnpackUnorm4(uint v)
{
	return float4(v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, v >> 24) / 255.0;
}

// The mean light a texture reflects around the vertex, over the texel of the mip where one is as large as a
// triangle, or the whole texture where it repeats. The mips hold means of encoded colours, which are darker:
// this one is taken of linear ones. What an alpha test removes has no say
float3 SampleMean(Texture2D<float4> image, float2 uv, bool glow)
{
	static const uint TAPS = 8;
	float2 size;
	float mips;
	image.GetDimensions(0, size.x, size.y, mips);
	if (mips == 0.0)
		return glow ? 0.0 : 0.5;
	float mip = clamp(log2(max(UVDensity * max(size.x, size.y), 1.0)) - 1.0, 0.0, mips - 1.0);
	float2 texel = exp2(mip) / size;
	float fine = max(mip - log2(TAPS), 0.0);
	float3 sum = 0.0;
	float weightSum = 0.0;
	for (uint i = 0; i < TAPS * TAPS; i++) {
		float2 offset = (float2(i % TAPS, i / TAPS) + 0.5) / TAPS - 0.5;
		float4 color = image.SampleLevel(LinearWrapSampler, uv + offset * texel, fine);
		float weight = AlphaTested && !glow ? max(color.a, 1e-3) : 1.0;
		sum += weight * ColorManagement::SceneToLinear(glow ? ColorManagement::TextureToWorking(color.rgb) : Color::Albedo(ColorManagement::DiffuseToWorking(color.rgb)));
		weightSum += weight;
	}
	return ColorManagement::LinearToScene(sum / weightSum);
}

float3 SampleDiffuse(Texture2D<float4> diffuse, float2 uv)
{
	return SampleMean(diffuse, uv, false);
}

uint PackColor(float3 color)
{
	uint3 q = uint3(sqrt(saturate(color)) * 255.0 + 0.5);
	return q.x | (q.y << 8) | (q.z << 16);
}

#if !defined(LANDSCAPE)
float4 SamplePalette(float2 place)
{
	float2 size;
	GlowMap.GetDimensions(size.x, size.y);
	return GlowMap.SampleLevel(LinearWrapSampler, clamp(place, 0.5 / size, 1.0 - 0.5 / size), 0);
}

// The light an effect adds around a place, over a square of the texture with the given side, summed as linear light.
// A palette is looked up by the texture across and the vertex down, and is so steep that it must be looked up for
// single texels: that of a mean is far darker than the mean of what it gives
float3 SampleEffect(float2 uv, float side, uint taps, float4 vertexColor)
{
	float2 size;
	float mips;
	Diffuse[0].GetDimensions(0, size.x, size.y, mips);
	if (mips == 0.0)
		return ColorManagement::SceneToLinear(vertexColor.rgb * vertexColor.a);
	float mip = log2(max(side * max(size.x, size.y), 1.0)) - log2(taps);
	if (UsePaletteColor || UsePaletteAlpha)
		mip -= 2.0;
	mip = clamp(mip, 0.0, mips - 1.0);
	float3 tint = UsePaletteColor ? 1.0 : ColorManagement::SRGBToWorking(vertexColor.rgb);
	float3 sum = 0.0;
	for (uint i = 0; i < taps * taps; i++) {
		float2 offset = (float2(i % taps, i / taps) + 0.5) / taps - 0.5;
		float4 color = Diffuse[0].SampleLevel(LinearWrapSampler, uv + offset * side, mip);
		float alpha = UsePaletteAlpha ? SamplePalette(float2(color.a, PaletteAlphaRow * vertexColor.a)).a : vertexColor.a * (UseTextureAlpha ? color.a : 1.0);
		if (UsePaletteColor)
			color.rgb = SamplePalette(float2(color.g, PaletteRow * vertexColor.r)).rgb;
		sum += ColorManagement::SceneToLinear(ColorManagement::TextureToWorking(color.rgb) * tint * alpha);
	}
	return sum / (taps * taps);
}

float4 EffectTint(float4 vertexColor)
{
	return float4(UseVertexColor ? vertexColor.rgb : 1.0, UseVertexAlpha ? vertexColor.a : 1.0);
}

float3 MeanEffect(float2 uv, float4 vertexColor)
{
	float3 sum = 0.0;
	if (PointCount) {
		for (uint i = 0; i < PointCount; i++)
			sum += SampleEffect(PointPlaces[i].xy, PointPlaces[i].z, 8, EffectTint(PointTints[i])) / PointCount;
	} else {
		sum = SampleEffect(uv, min(UVDensity, 1.0), UsePaletteColor || UsePaletteAlpha ? 32 : 8, EffectTint(vertexColor));
	}
	return ColorManagement::LinearToScene(sum);
}
#endif

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	if (index >= VertexCount)
		return;
	BakeVertex vertex = Vertices[FirstVertex + index];
	float2 uv = VertexUV(vertex);
	float4 vertexColor = UnpackUnorm4(vertex.color);

#if defined(LANDSCAPE)
	float4 weights0 = UnpackUnorm4(vertex.landWeights.x), weights1 = UnpackUnorm4(vertex.landWeights.y);
	float weights[6] = { weights0.x, weights0.y, weights0.z, weights0.w, weights1.x, weights1.y };
	float4 sum = 0.0;
	[unroll] for (uint i = 0; i < 6; i++)
	{
		if (i < TextureCount)
			sum += weights[i] * float4(SampleDiffuse(Diffuse[i], uv), 1.0);
	}
	// The terrain's vertex colours tint it but do not darken it
	vertexColor.rgb /= max(max(vertexColor.r, max(vertexColor.g, vertexColor.b)), 1.0 / 255.0);
	float3 albedo = sum.w > 0.0 ? sum.rgb / sum.w : SampleDiffuse(Diffuse[0], uv);
#else
	float3 albedo;
	if (Effect)
		albedo = MeanEffect(uv, vertexColor);
	else
		albedo = SampleDiffuse(Diffuse[0], uv);
#endif

	if (UseVertexColor && !Effect)
		albedo *= ColorManagement::SRGBToWorking(vertexColor.rgb);
	Colors[FirstColor + index] = PackColor(albedo) | uint((UseVertexColor ? vertexColor.a : 1.0) * 255.0 + 0.5) << 24;
#if !defined(LANDSCAPE)
	if (FirstGlow)
		Colors[FirstGlow + index] = PackColor(SampleMean(GlowMap, uv, true));
#endif
}
