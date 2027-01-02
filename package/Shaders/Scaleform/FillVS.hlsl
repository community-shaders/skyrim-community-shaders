// Scaleform GFx 3.3's fill vertex shaders (GRendererD3D1x, the game's first vertex shader table).
//
// VS_KIND, the game renderer's vertex shader index:
//   1 XY16i, one texgen (the solid, bitmap and line draws)   2 glyph: XY32f, TEXCOORD0, COLOR0 (DrawBitmaps)
//   3 XY16iC32, one texgen                                  4 XY16iCF32, one texgen   5 XY16iCF32, two texgens
// VS_3D: the 3D twin of the kind (the renderer's index + 6): mvp is the full float4x4.

#ifndef VS_KIND
#	define VS_KIND 1
#endif

#include "Scaleform/Fill.hlsli"

ScaleformFillVaryings main(uint vertexID : SV_VertexID)
{
	const uint address = ScaleformVertexAddress(vertexID);
#if VS_KIND == 2
	const float4 pos = ScaleformFloat2(address);
#else
	const float4 pos = ScaleformPositionXY16i(address);
#endif

	ScaleformFillVaryings output;
	output.color = 0.0f;
	output.factor = 0.0f;
	output.tc0 = 0.0f;
	output.tc1 = 0.0f;
	output.position = pos;
#if defined(VS_3D)
	// mul(pos, mvp) of a column-major float4x4: each memory row is a column.
	output.position = float4(dot(pos, FillRecord.mvp[0]), dot(pos, FillRecord.mvp[1]), dot(pos, FillRecord.mvp[2]), dot(pos, FillRecord.mvp[3]));
#else
	output.position.x = dot(pos, FillRecord.mvp[0]);
	output.position.y = dot(pos, FillRecord.mvp[1]);
#endif
#if VS_KIND == 2
	output.tc0 = ScaleformFloat2(address + 8).xy;
	output.color = ScaleformColorR8G8B8A8(address + 16).bgra;
#else
	output.tc0.x = dot(pos, FillRecord.texgen[0]);
	output.tc0.y = dot(pos, FillRecord.texgen[1]);
#endif
#if VS_KIND >= 3
	output.color = ScaleformColorR8G8B8A8(address + 4);
#endif
#if VS_KIND >= 4
	output.factor = ScaleformColorR8G8B8A8(address + 8);
#endif
#if VS_KIND == 5
	output.tc1.x = dot(pos, FillRecord.texgen[2]);
	output.tc1.y = dot(pos, FillRecord.texgen[3]);
#endif
	return output;
}
