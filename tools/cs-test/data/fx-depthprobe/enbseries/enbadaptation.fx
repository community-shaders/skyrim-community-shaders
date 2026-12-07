// pp-fx test preset: a plain adaptation, so the graph's publish of it can be checked against D3D11.
#include "parity_common.fxh"

Texture2D TextureCurrent;
Texture2D TexturePrevious;

float4 PS_Downsample(VS_OUTPUT_POST IN) : SV_Target
{
	float sum = 0.0;
	for (int y = 0; y < 4; y++)
		for (int x = 0; x < 4; x++)
			sum += dot(TextureCurrent.Sample(Smp, IN.txcoord + (float2(x, y) - 1.5) / 64.0).rgb, float3(0.2125, 0.7154, 0.0721));
	return sum / 16.0;
}

float4 PS_Draw(VS_OUTPUT_POST IN) : SV_Target
{
	float sum = 0.0;
	for (int y = 0; y < 16; y++)
		for (int x = 0; x < 16; x++)
			sum += TextureCurrent.Load(int3(x, y, 0)).x;
	float previous = TexturePrevious.Load(int3(0, 0, 0)).x;
	if (!(previous > 0.0))
		previous = sum / 256.0;
	return clamp(lerp(previous, sum / 256.0, 0.05), 0.02, 16.0);
}

technique11 Downsample
{
	pass p0
	{
		SetVertexShader(CompileShader(vs_5_0, VS_Quad()));
		SetPixelShader(CompileShader(ps_5_0, PS_Downsample()));
	}
}

technique11 Draw
{
	pass p0
	{
		SetVertexShader(CompileShader(vs_5_0, VS_Quad()));
		SetPixelShader(CompileShader(ps_5_0, PS_Draw()));
	}
}
