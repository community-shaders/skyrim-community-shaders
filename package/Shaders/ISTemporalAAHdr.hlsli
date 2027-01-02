// The HDR working space of ISTemporalAA and of its water form.
#ifndef __ISTEMPORALAA_HDR_HLSLI__
#define __ISTEMPORALAA_HDR_HLSLI__

#include "Common/Color.hlsli"
#include "Common/DisplayMapping.hlsli"

// Internal working space for TAA is PQ/BT2020.
// PQ maps [0, 10000 nits] to [0, 1], so the vanilla 1.001 bracket ceiling is correct —
// nothing in the scene legitimately exceeds 1.0 PQ. This is why PQ avoids the bracket
// collapse that caused halos with the linear BT2020 working space.
float3 ConvertRenderInput(float3 gammaColor)
{
	return DisplayMapping::LinearToPQ(Color::BT709ToBT2020(TransferFunctions::SignedGamma22ToLinear(gammaColor)), 10000.0);
}
float3 ConvertRenderOutput(float3 pqColor)
{
	return TransferFunctions::LinearToSignedGamma22(Color::BT2020ToBT709(DisplayMapping::PQtoLinear(pqColor, 10000.0)));
}
// Feedback luma round-trip: feedbackOut.x is read back as history.x next frame.
// Game gamma exceeds 1.0 above paper white, so HDRDisplay makes the feedback RT float.
float EncodeFeedbackLuma(float pqLuma)
{
	// PQ → linear (single channel: luma only, no colour transform needed)
	float linearLuma = DisplayMapping::PQtoLinear(pqLuma.xxx, 10000.0).x;
	return TransferFunctions::LinearToSignedGamma22(linearLuma);
}
float DecodeFeedbackLuma(float gammaLuma)
{
	float linearLuma = TransferFunctions::SignedGamma22ToLinear(gammaLuma);
	return DisplayMapping::LinearToPQ(linearLuma.xxx, 10000.0).x;
}

#endif
