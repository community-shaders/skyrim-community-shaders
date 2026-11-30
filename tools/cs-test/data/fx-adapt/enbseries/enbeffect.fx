// pp-fx test preset: exposure from the adaptation, then a simple tone map.
#include "parity_common.fxh"

Texture2D TextureColor;
Texture2D TextureAdaptation;

float4 PS_Draw(VS_OUTPUT_POST IN) : SV_Target
{
	float3 c = TextureColor.Sample(Smp, IN.txcoord).rgb;
	float adapted = max(TextureAdaptation.Load(int3(0, 0, 0)).x, 0.02);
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
