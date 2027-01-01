// Preprocess vanilla UI for Frame Gen compositing.
// HDR path converts UI to PQ/BT.2020 using configured paper white.
// SDR path keeps gamma UI and only clamps negatives.

#include "Common/Color.hlsli"

Texture2D<float4> ScenePQ : register(t0);
Texture2D<float4> MagicPreview : register(t1);
RWTexture2D<float4> UITex : register(u0);

cbuffer PerFrame : register(b0)
{
	float enableHDR : packoffset(c0.x);                 ///< 1.0 = HDR output with PQ, 0.0 = SDR output with gamma
	float paperWhite : packoffset(c0.y);                ///< Reference white in nits (used by HDR UI conversion)
	float peakNits : packoffset(c0.z);                  ///< Maximum display brightness in nits for HDR (unused here)
	float skipUIComposite : packoffset(c0.w);           ///< Unused in this shader
	float uiBrightness : packoffset(c1.x);              ///< UI brightness multiplier
	float isSceneLinear : packoffset(c1.y);             ///< Unused in this shader
	float isMainOrLoadingMenu : packoffset(c1.z);       ///< Unused; layout matches HDRDataCB
	float fgTweenMenuMidAlphaBoost : packoffset(c1.w);  ///< 1 = TweenMenu open: apply mid-alpha AA boost only for pause UI
	float hasMagicPreview : packoffset(c2.z);
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	// Bounds check to prevent UAV out-of-bounds reads/writes
	uint width, height;
	UITex.GetDimensions(width, height);
	if (dispatchID.x >= width || dispatchID.y >= height)
		return;

	float4 ui = UITex[dispatchID.xy];

	bool hdrEnabled = enableHDR > 0.5;

	if (hdrEnabled) {
		// FidelityFX FG blends in PQ space, so UI must be PQ/BT.2020.
		const float uiReferenceNits = max(paperWhite, 1.0);

		// A translucent base can leave opacity beyond the glow. Only reduce it
		// where the final UI still matches the model captured before Scaleform.
		float peak = max(ui.r, max(ui.g, ui.b));
		[branch] if (hasMagicPreview > 0.5 && ui.a > peak)
		{
			if (all(MagicPreview.Load(int3(dispatchID.xy, 0)) == ui))
				ui.a = peak;
		}

		// Keep low input alpha for background compensation below, but give
		// additive light enough coverage to avoid an unweighted PQ value.
		float aIn = max(ui.a, peak);
		if (aIn > 0.0) {
			// Pause menu only: raise coverage in the soft AA band to avoid washout.
			float aOut = aIn;
			if (fgTweenMenuMidAlphaBoost > 0.5) {
				float midBand = smoothstep(0.3, 0.35, aIn) * (1.0 - smoothstep(0.55, 0.6, aIn));
				const float fgMidAlphaBoost = 0.12;
				aOut = saturate(aIn + midBand * fgMidAlphaBoost);
			}

			float3 uiStraight = ui.rgb / aIn;
			float3 uiLinear = TransferFunctions::Gamma22ToLinear(max(0, uiStraight));
			float3 uiBT2020 = Color::BT709ToBT2020(uiLinear);
			float3 uiNits = uiBT2020 * uiReferenceNits * uiBrightness;
			if (aIn > ui.a) {
				// Raising coverage hides part of the background. Include just that
				// fraction in the glow, in the same gamma space as HDROutputCS.
				float3 sceneNits = Color::pq::Decode(ScenePQ.Load(int3(dispatchID.xy, 0)).rgb, 1.0);
				float3 background = TransferFunctions::LinearToGamma22(sceneNits) * ((aIn - ui.a) / aIn);
				uiNits = TransferFunctions::Gamma22ToLinear(TransferFunctions::LinearToGamma22(uiNits) + background);
			}
			ui.rgb = Color::pq::Encode(uiNits / 10000.0, 10000.0) * aOut;
			ui.a = aOut;
		}
	} else {
		// SDR path: keep premultiplied gamma UI, clamp negatives only.
		ui.rgb = max(0, ui.rgb);
		UITex[dispatchID.xy] = ui;
		return;
	}

	UITex[dispatchID.xy] = ui;
}
