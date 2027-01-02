// HistogramAutoExposure::AutoExposureCB. The padding is a vector, not an array, so the struct packs tightly for the latch.
struct AutoExposureConstants
{
	float2 AdaptArea;
	float2 AdaptationRange;
	float AdaptLerp;
	float ExposureCompensation;
	float PurkinjeStartEV;
	float PurkinjeMaxEV;
	float PurkinjeStrength;
	float ExposureTarget;

	float2 pad;
};
