/**
 * @file HDROutputCS.hlsl
 * @brief The composite with HDR on: gamma 2.2 decode, paper-white × (nits/203), BT.2020, PQ. SDR has no composite.
 */

// The pass (HDRDisplayPasses.cpp) gives heap handles in the push block, the shared constant buffers'
// too (ORG_SHARED_CONSTANTS), and the per-frame values as a latch region.
#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"
#include "HDRDisplay/HDROutputConstants.hlsli"

#define HDR_OUTPUT_RESOURCES(X)               \
	X(SHARED, ConstantBuffer, Shared, 0)      \
	X(SRV, Texture2D<float4>, SceneTex, 0)    \
	X(SRV, Texture2D<float4>, UITex, 1)       \
	X(UAV, RWTexture2D<float4>, HDROutput, 0) \
	X(LATCH, HDROutputConstants, PerFrame, 0)
ORG_PUSH_BLOCK(HDR_OUTPUT_RESOURCES(ORG_HANDLE))

#include "Common/Color.hlsli"
#include "Common/DisplayMapping.hlsli"
#include "Common/SharedData.hlsli"
HDR_OUTPUT_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	uint width, height;
	HDROutput.GetDimensions(width, height);
	if (dispatchID.x >= width || dispatchID.y >= height)
		return;

	float4 scene = PerFrame.omitScene > 0.5 ? float4(0.0, 0.0, 0.0, 0.0) : SceneTex[dispatchID.xy];
	float4 ui = PerFrame.omitUI > 0.5 ? float4(0.0, 0.0, 0.0, 0.0) : UITex[dispatchID.xy];

	bool isMainLoading = PerFrame.isMainOrLoadingMenu > 0.5;
	bool postProcessOutput = SharedData::TonemapOwner == SharedData::TonemapOwnerPostProcessing && !isMainLoading;

	bool sceneIsLinear = PerFrame.isSceneLinear > 0.5 || postProcessOutput;

	if (PerFrame.applyAutoHDR > 0.5) {
		float3 outputColor = sceneIsLinear ? scene.xyz : TransferFunctions::SignedGamma22ToLinear(scene.xyz);
		outputColor = DisplayMapping::PumboAutoHDR(outputColor, PerFrame.peakNits, PerFrame.paperWhite, 2.75, 1.0);
		scene.xyz = sceneIsLinear ? outputColor : TransferFunctions::LinearToSignedGamma22(outputColor);
	}

	float3 compositedColorLinear;

	if (sceneIsLinear) {
		float3 sceneLinear = max(0.0, scene.rgb);
		float3 uiLinear = TransferFunctions::Gamma22ToLinear(max(0.0, ui.rgb));
		if (!isMainLoading) {  // UI and scene can't be separated in main menu or loading screen
			// scale UI brightness (multiplier based on paperWhite)
			uiLinear *= PerFrame.uiBrightness;
		}
		if (postProcessOutput)
			uiLinear = Color::BT709ToBT2020(uiLinear);

		// Menu opacity is authored for gamma-space blending; blending in linear lets far more of the scene through.
		float3 compositedColorGamma22 = TransferFunctions::LinearToGamma22(uiLinear) + TransferFunctions::LinearToGamma22(sceneLinear) * (1.0 - ui.a);
		compositedColorLinear = TransferFunctions::Gamma22ToLinear(compositedColorGamma22);
	} else {
		float3 sceneGamma22 = scene.rgb;
		float3 uiGamma22 = ui.rgb;
		if (!isMainLoading) {  // UI and scene can't be separated in main menu or loading screen
			// scale UI brightness (multiplier based on paperWhite)
			float3 uiLinear = TransferFunctions::Gamma22ToLinear(max(0, uiGamma22));
			uiLinear *= PerFrame.uiBrightness;
			uiGamma22 = TransferFunctions::LinearToGamma22(uiLinear);
		}

		float3 compositedColorGamma22 = uiGamma22 + sceneGamma22 * (1.0 - ui.a);

		// Non-LL path: ISHDR output is gamma 2.2-encoded at this stage.
		compositedColorLinear = TransferFunctions::SignedGamma22ToLinear(compositedColorGamma22);
	}

	if (!postProcessOutput)
		compositedColorLinear = Color::BT709ToBT2020(compositedColorLinear);
	float3 finalColor = saturate(Color::pq::Encode(max(0.0, compositedColorLinear), PerFrame.paperWhite));

	HDROutput[dispatchID.xy] = float4(finalColor, 1.0);
}
