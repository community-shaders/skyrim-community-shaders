// The handle table of the rain's passes (RainOrg.hlsli), in order and by the shaders' names. C++ (RealRainPasses.cpp) includes this
// file too, so keep it to this macro.
#define RAIN_SKY_TABLE(X)                            \
	X(TexTrLut)                                      \
	X(TexSvLut)                                      \
	X(TexSkyTail)                                    \
	X(TexVolTr)                                      \
	X(TexVolLum)                                     \
	X(TexMediumCloudDepth)                           \
	X(TexVolCubeTr)                                  \
	X(TexVolCubeLum)                                 \
	X(TexVolCubeDepth)                               \
	X(ViewAtmosphereLuminance)                       \
	X(ViewAtmosphereTransmittance)                   \
	X(ViewAtmosphereData)                            \
	X(ExponentialHeightFogIntegratedLightScattering) \
	X(ExponentialHeightFogIntegratedLightScatteringFar)
