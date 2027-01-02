// Bink's tile copy: one textured quad per 256x256 tile of a decoded video frame, as the engine's own pair draws it (SE 512659 and 512660,
// AE 390230 and 390231). The vertex stage makes the quad of BSMovie::CreateTileQuad (SE 87910) from the push block.

#include "Common/OrgResources.hlsli"

struct BinkQuad
{
	float4 Rect;  // the tile's corners in clip space: left, top, right, bottom
	float4 UV;    // the tile's region of the movie texture: left, top, right, bottom
};

#define BINK_COPY_RESOURCES(X)            \
	X(SRV, Texture2D<float4>, TexBase, 0) \
	X(SAMPLER, SamplerState, SampBase, 0) \
	X(PUSH, BinkQuad, Quad, 0)
ORG_PUSH_BLOCK(BINK_COPY_RESOURCES(ORG_HANDLE))
BINK_COPY_RESOURCES(ORG_RESOURCE)

struct VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float2 TexCoord: TEXCOORD0;
};

VS_OUTPUT VSMain(uint vertexID : SV_VertexID)
{
	// Corner per vertex: the engine's index list 0, 1, 2, 0, 2, 3.
	const uint corner = vertexID < 3 ? vertexID : (vertexID == 3 ? 0 : vertexID - 2);
	const float2 uv = float2(corner >= 2 ? 1.0 : 0.0, (corner == 1 || corner == 2) ? 1.0 : 0.0);

	VS_OUTPUT output;
	output.Position = float4(lerp(Quad.Rect.xy, Quad.Rect.zw, uv), 0.0, 1.0);
	output.TexCoord = lerp(Quad.UV.xy, Quad.UV.zw, uv);
	return output;
}

float4 PSMain(VS_OUTPUT input) : SV_Target0
{
	// The engine samples a texture per tile, clamped. Here a tile is a region of the movie texture.
	float2 size;
	TexBase.GetDimensions(size.x, size.y);
	const float2 inset = 0.5 / size;
	const float2 texCoord = clamp(input.TexCoord, Quad.UV.xy + inset, Quad.UV.zw - inset);
	// The decoder writes BGRA into an R8G8B8A8 texture.
	return TexBase.Sample(SampBase, texCoord).zyxw;
}
