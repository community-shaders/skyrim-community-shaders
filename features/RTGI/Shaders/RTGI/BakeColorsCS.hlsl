#include "RTGI/Bake.hlsli"

// Writes a mesh's albedo to its vertices, so that a ray needs no texture where it hits

float4 UnpackUnorm4(uint v)
{
	return float4(v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, v >> 24) / 255.0;
}

// The mean light a texture reflects around the vertex, over the texel of the mip where one is as large as a
// triangle, or the whole texture where it repeats. The mips hold means of encoded colours, which are darker:
// this one is taken of linear ones. What an alpha test removes has no say, nor has what does not glow
float3 SampleDiffuse(Texture2D<float4> diffuse, float2 uv, float4 vertexColor)
{
	static const uint TAPS = 8;
	float2 size;
	float mips;
	diffuse.GetDimensions(0, size.x, size.y, mips);
	if (mips == 0.0)
		return Glow ? 1.0 : 0.5;
	float mip = clamp(log2(max(UVDensity * max(size.x, size.y), 1.0)) - 1.0, 0.0, mips - 1.0);
	float2 texel = exp2(mip) / size;
	float fine = max(mip - log2(TAPS), 0.0);
	float3 sum = 0.0;
	float weightSum = 0.0;
	for (uint i = 0; i < TAPS * TAPS; i++) {
		float2 offset = (float2(i % TAPS, i / TAPS) + 0.5) / TAPS - 0.5;
		float4 color = diffuse.SampleLevel(LinearWrapSampler, uv + offset * texel, fine);
		float weight = AlphaTested ? max(color.a, 1e-3) : 1.0;
		if (Glow) {
			float3 light = GlowLight(color, vertexColor);
			weight = max(max(light.r, max(light.g, light.b)), 1e-6);
			sum += light;
		} else {
			sum += weight * ColorManagement::SceneToLinear(Color::Albedo(ColorManagement::DiffuseToWorking(color.rgb)));
		}
		weightSum += weight;
	}
	return ColorManagement::LinearToScene(sum / weightSum);
}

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
			sum += weights[i] * float4(SampleDiffuse(Diffuse[i], uv, 1.0), 1.0);
	}
	// The terrain's vertex colours tint it but do not darken it
	vertexColor.rgb /= max(max(vertexColor.r, max(vertexColor.g, vertexColor.b)), 1.0 / 255.0);
	float3 albedo = sum.w > 0.0 ? sum.rgb / sum.w : SampleDiffuse(Diffuse[0], uv, 1.0);
#else
	float3 albedo = SampleDiffuse(Diffuse[0], uv, float4(UseVertexColor ? vertexColor.r : 1.0, 1.0, 1.0, UseVertexAlpha ? vertexColor.a : 1.0));
#endif

	if (UseVertexColor && !UsePaletteColor)
		albedo *= ColorManagement::SRGBToWorking(vertexColor.rgb);
	uint3 q = uint3(sqrt(saturate(albedo)) * 255.0 + 0.5);
	Colors[FirstColor + index] = q.x | (q.y << 8) | (q.z << 16);
}
