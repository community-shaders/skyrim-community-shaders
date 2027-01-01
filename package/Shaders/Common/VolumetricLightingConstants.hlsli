// Each volumetric lighting shader's constants. Included by them and by Features/VolumetricLighting/VolumetricLightingPasses.cpp.

// ISPerlinNoiseCS.
struct PerlinNoiseConstants
{
	float4 Size;  // the noise volume's
};

// ISVolumetricLightingAccumulateCS. Rows 0-23: the engine's PerTechnique (0x180 bytes). Row 24: x the inverse repartition's exponent.
struct VolumetricLightingGenerateConstants
{
	float4 Rows[25];
};

// ISApplyVolumetricLighting.
struct VolumetricLightingApplyConstants
{
	float4 IntensityTemporal;  // g_IntensityX_TemporalY
	float4 Repartition;        // x: the repartition's exponent
};

// ISVolumetricLightingBlurCS.
struct VolumetricLightingBlurConstants
{
	int2 screenSize;
	int2 screenSizeMin1;
};
