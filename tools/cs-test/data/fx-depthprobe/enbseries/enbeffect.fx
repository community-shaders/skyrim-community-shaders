// Depth probe: left half shows the input colour with no exposure, right half the depth the FX chain reads (TextureDepth) as
// grey, with pixels at the far plane red. Geometry missing from that depth shows as red where the left half has it.
#include "parity_common.fxh"

Texture2D TextureColor;
Texture2D TextureDepth;

float4 PS_Draw(VS_OUTPUT_POST IN) : SV_Target
{
	// A magenta band at the bottom shows that this pass draws at all.
	if (IN.txcoord.y > 0.95)
		return float4(1.0, 0.0, 1.0, 1.0);
	if (IN.txcoord.x < 0.5) {
		float3 c = TextureColor.Sample(Smp, IN.txcoord).rgb;
		return float4(c / (1.0 + c), 1.0);
	}
	// The same pixel the left half shows, so both halves cover one view.
	float2 uv = float2(IN.txcoord.x - 0.5, IN.txcoord.y);
	float d = TextureDepth.Sample(Smp, uv).x;
	if (d >= 0.999999)
		return float4(1.0, 0.0, 0.0, 1.0);
	float g = pow(saturate(d), 64.0);
	return float4(g, g, g, 1.0);
}

technique11 Draw
{
	pass p0
	{
		SetVertexShader(CompileShader(vs_5_0, VS_Quad()));
		SetPixelShader(CompileShader(ps_5_0, PS_Draw()));
	}
}
