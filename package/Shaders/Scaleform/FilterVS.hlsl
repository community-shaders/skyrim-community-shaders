// Scaleform GFx 3.3's filter vertex shader (GRendererD3D1x, slot 1 of the game's second vertex shader table).
// It draws DrawBlurRect's and DrawColorMatrixRect's rectangles.

#include "Scaleform/Filter.hlsli"

ScaleformFilterVaryings main(uint vertexID : SV_VertexID)
{
	const uint address = FilterVertexOffset + vertexID * 24;
	const float4 pos = asfloat(FilterGeometry.Load4(address));
	ScaleformFilterVaryings output;
	output.tc = asfloat(FilterGeometry.Load2(address + 16));
	// mul(pos, mvp) of a column-major float4x4: each memory row is a column.
	output.vpos = float4(dot(pos, FilterVertex.mvp[0]), dot(pos, FilterVertex.mvp[1]), dot(pos, FilterVertex.mvp[2]), dot(pos, FilterVertex.mvp[3]));
	return output;
}
