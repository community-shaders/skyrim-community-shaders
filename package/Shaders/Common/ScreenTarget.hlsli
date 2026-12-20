#ifndef __SCREEN_TARGET_DEPENDENCY_HLSL__
#define __SCREEN_TARGET_DEPENDENCY_HLSL__

// Native mode sizes some screen targets by the render resolution (RenderSizedColour in EngineTargetDeclare.cpp): the render
// rectangle at the top left of the screen fills the texture. A dynamic-resolution screen position is relative to the screen,
// SharedData::BufferDim, so a read of such a target scales the position by the screen over the texture's size. The scale is 1
// for a screen-sized texture, and the D3D11 build has only those.
//
//   const float3 colour = Tex.Sample(Sampler, ScreenTargetUv(screenPositionDR, Tex)).xyz;

#if defined(CS_ORG_BINDLESS)
#	include "Common/SharedData.hlsli"

/** a_screenUvDr, a dynamic-resolution screen position, as a texture coordinate of a_texture. */
float2 ScreenTargetUv(float2 a_screenUvDr, Texture2D<float4> a_texture)
{
	uint width, height;
	a_texture.GetDimensions(width, height);
	return a_screenUvDr * SharedData::BufferDim.xy / float2(width, height);
}
#else
float2 ScreenTargetUv(float2 a_screenUvDr, Texture2D<float4> a_texture)
{
	return a_screenUvDr;
}
#endif

#endif  // __SCREEN_TARGET_DEPENDENCY_HLSL__
