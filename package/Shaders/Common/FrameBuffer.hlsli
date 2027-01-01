#ifndef __FRAMEBUFFER_DEPENDENCY_HLSL__
#define __FRAMEBUFFER_DEPENDENCY_HLSL__

#include "Common/NamespacedCBuffer.hlsli"

namespace FrameBuffer
{

	ORG_SHARED_CBUFFER(PerFrame, FrameBuffer, 12)
	{
		row_major float4x4 NSCB(FrameBuffer, CameraView) ORG_SHARED_PACKOFFSET(c0);
		row_major float4x4 NSCB(FrameBuffer, CameraProj) ORG_SHARED_PACKOFFSET(c4);
		row_major float4x4 NSCB(FrameBuffer, CameraViewProj) ORG_SHARED_PACKOFFSET(c8);
		row_major float4x4 NSCB(FrameBuffer, CameraViewProjUnjittered) ORG_SHARED_PACKOFFSET(c12);
		row_major float4x4 NSCB(FrameBuffer, CameraPreviousViewProjUnjittered) ORG_SHARED_PACKOFFSET(c16);
		row_major float4x4 NSCB(FrameBuffer, CameraProjUnjitteredInverse) ORG_SHARED_PACKOFFSET(c20);  // the engine writes the inverse first
		row_major float4x4 NSCB(FrameBuffer, CameraProjUnjittered) ORG_SHARED_PACKOFFSET(c24);
		row_major float4x4 NSCB(FrameBuffer, CameraViewInverse) ORG_SHARED_PACKOFFSET(c28);
		row_major float4x4 NSCB(FrameBuffer, CameraViewProjInverse) ORG_SHARED_PACKOFFSET(c32);
		row_major float4x4 NSCB(FrameBuffer, CameraProjInverse) ORG_SHARED_PACKOFFSET(c36);
		float4 NSCB(FrameBuffer, CameraPosAdjust) ORG_SHARED_PACKOFFSET(c40);
		float4 NSCB(FrameBuffer, CameraPreviousPosAdjust) ORG_SHARED_PACKOFFSET(c41);   // fDRClampOffset in w
		float4 NSCB(FrameBuffer, FrameParams) ORG_SHARED_PACKOFFSET(c42);               // inverse fGamma in x, some flags in yzw
		float4 NSCB(FrameBuffer, DynamicResolutionParams1) ORG_SHARED_PACKOFFSET(c43);  // 1 in every component (FrameCamera::WriteFullSizeRatios)
		float4 NSCB(FrameBuffer, DynamicResolutionParams2) ORG_SHARED_PACKOFFSET(c44);  // 1 in xy, 1 - fDRClampOffset in zw
	};
	ORG_SHARED_VIEW(FrameBuffer)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraView)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraProj)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraViewProj)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraViewProjUnjittered)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraPreviousViewProjUnjittered)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraProjUnjittered)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraProjUnjitteredInverse)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraViewInverse)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraViewProjInverse)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4x4, CameraProjInverse)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4, CameraPosAdjust)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4, CameraPreviousPosAdjust)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4, FrameParams)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4, DynamicResolutionParams1)
	ORG_SHARED_ALIAS(FrameBuffer, FrameBuffer, float4, DynamicResolutionParams2)

	/** @brief Clamps screen UVs to the frame, short of its right edge by fDRClampOffset. What is drawn always fills its target. */
	float2 ClampDynamicResolutionAdjustedScreenPosition(float2 screenPosition)
	{
		float2 minValue = 0;
		float2 maxValue = float2(DynamicResolutionParams2.z, 1);
		return clamp(screenPosition, minValue, maxValue);
	}

	// Projects a world-space (camera-relative) point into NDC using CameraViewProj
	// and returns the post-perspective z (NDC depth). Combine with SharedData::GetScreenDepth
	// to get a linear view-space distance suitable for cascade-split comparisons.
	float GetShadowDepth(float3 positionWS)
	{
		float4 positionCS = mul(FrameBuffer::CameraViewProj, float4(positionWS, 1));
		return positionCS.z / positionCS.w;
	}

	float2 GetDynamicResolutionAdjustedScreenPosition(float2 screenPosition)
	{
		return ClampDynamicResolutionAdjustedScreenPosition(screenPosition);
	}

	float3 GetDynamicResolutionAdjustedScreenPosition(float3 screenPosition)
	{
		return float3(GetDynamicResolutionAdjustedScreenPosition(screenPosition.xy), screenPosition.z);
	}

	float3 ToSRGBColor(float3 linearColor)
	{
		return pow(abs(linearColor), FrameParams.x);
	}

	float3 WorldToView(float3 x, bool is_position = true)
	{
		float4 newPosition = float4(x, (float)is_position);
		return mul(CameraView, newPosition).xyz;
	}

	float3 ViewToWorld(float3 x, bool is_position = true)
	{
		float4 newPosition = float4(x, (float)is_position);
		return mul(CameraViewInverse, newPosition).xyz;
	}

	float2 ViewToUV(float3 x, bool is_position = true)
	{
		float4 newPosition = float4(x, (float)is_position);
		float4 uv = mul(CameraProj, newPosition);
		return (uv.xy / uv.w) * float2(0.5f, -0.5f) + 0.5f;
	}

	bool IsOutsideFrame(float2 uv)
	{
		return any(uv < float2(0, 0)) || any(uv > float2(1, 1));
	}

}

#endif  //__FRAMEBUFFER_DEPENDENCY_HLSL__
