// Probe: left half shows the input colour with no exposure, right half the preset's image,
// and the top-left square the adaptation value.
#include "parity_common.fxh"

Texture2D TextureColor;
Texture2D TextureAdaptation;

float4 PS_Draw(VS_OUTPUT_POST IN) : SV_Target
{
	float3 c = TextureColor.Sample(Smp, IN.txcoord).rgb;
	float raw = TextureAdaptation.Load(int3(0, 0, 0)).x;
	// A magenta band at the bottom shows that this pass draws at all.
	if (IN.txcoord.y > 0.95)
		return float4(1.0, 0.0, 1.0, 1.0);
	if (IN.txcoord.x < 0.05 && IN.txcoord.y < 0.09)
		return float4(raw / (1.0 + raw), frac(raw), raw > 1.0 ? 1.0 : 0.0, 1.0);
	if (IN.txcoord.x < 0.5)
		return float4(c / (1.0 + c), 1.0);
	float adapted = max(raw, 0.02);
	c *= 0.25 / adapted;
	c = c / (1.0 + c);
	return float4(c, 1.0);
}

technique11 Draw
{
	pass p0
	{
		SetVertexShader(CompileShader(vs_5_0, VS_Quad()));
		SetPixelShader(CompileShader(ps_5_0, PS_Draw()));
	}
}
