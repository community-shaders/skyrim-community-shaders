// LocalExposure::LocalExposureCB.
struct LocalExposureConstants
{
	float ManualExposure;
	float Strength;
	float HighlightContrast;
	float ShadowContrast;

	float DetailStrength;
	float BaseBlend;
	float BlurRadius;
	float MiddleGreyBias;

	float HighlightThreshold;
	float ShadowThreshold;
	float HighlightThresholdStrength;
	float ShadowThresholdStrength;

	uint InputWidth;
	uint InputHeight;
	uint BlurredWidth;
	uint BlurredHeight;

	float LogLuminanceMin;
	float LogLuminanceMax;
	float2 Padding1;
};
