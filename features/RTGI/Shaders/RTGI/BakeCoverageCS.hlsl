#include "RTGI/Bake.hlsli"
#include "RTGI/Bvh.hlsli"

StructuredBuffer<RTGI::BvhTriangle> MeshTriangles : register(t7);

// Writes how much of an alpha tested triangle the test leaves, so that a ray needs no texture there: a byte for
// the quarter at each corner and one for the middle. Of an effect it is how bright it is. They lie before the mesh's colours, in reverse
[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	static const uint TAPS = 8;
	if (index >= TriangleCount)
		return;
	RTGI::BvhTriangle triangle_ = MeshTriangles[FirstTriangle + index];
	uint3 corners = uint3(triangle_.vertices01 & 0xFFFF, triangle_.vertices01 >> 16, triangle_.vertex2);
	float2 uv[3];
	float vertexAlpha[3];
	float vertexRed[3];
	[unroll] for (uint k = 0; k < 3; k++)
	{
		BakeVertex vertex = Vertices[FirstVertex + corners[k]];
		uv[k] = VertexUV(vertex);
		vertexAlpha[k] = UseVertexAlpha ? (vertex.color >> 24) / 255.0 : 1.0;
		vertexRed[k] = UseVertexColor ? (vertex.color & 0xFF) / 255.0 : 1.0;
	}

	// The mip whose texels are as far apart as the taps
	float2 size;
	float mips;
	Diffuse[0].GetDimensions(0, size.x, size.y, mips);
	float2 side1 = (uv[1] - uv[0]) * size, side2 = (uv[2] - uv[0]) * size;
	float area = abs(side1.x * side2.y - side1.y * side2.x) * 0.5;
	float mip = clamp(0.5 * log2(max(area / (4 * TAPS * TAPS), 1.0)), 0.0, max(mips - 1.0, 0.0));

	uint packed = 0;
	for (uint part = 0; part < 4; part++) {
		float passed = 0.0;
		for (uint i = 0; i < TAPS * TAPS; i++) {
			float2 at = (float2(i % TAPS, i / TAPS) + 0.5) / TAPS;
			if (at.x + at.y > 1.0)
				at = 1.0 - at;
			float3 inner = float3(1.0 - at.x - at.y, at);
			float3 weights = part < 3 ? 0.5 * (inner + float3(part == 0, part == 1, part == 2)) : 0.5 * (1.0 - inner);
			float4 texel = mips == 0.0 ? 1.0 : Diffuse[0].SampleLevel(LinearWrapSampler, weights.x * uv[0] + weights.y * uv[1] + weights.z * uv[2], mip);
			float alpha = dot(weights, float3(vertexAlpha[0], vertexAlpha[1], vertexAlpha[2]));
			if (Glow) {
				float3 light = GlowLight(texel, float4(dot(weights, float3(vertexRed[0], vertexRed[1], vertexRed[2])), 1.0, 1.0, alpha));
				passed += min(max(light.r, max(light.g, light.b)), 1.0);
			} else {
				passed += alpha * texel.a > AlphaThreshold;
			}
		}
		packed |= uint(passed / (TAPS * TAPS) * 255.0 + 0.5) << (part * 8);
	}
	Colors[FirstColor - 1 - index] = packed;
}
