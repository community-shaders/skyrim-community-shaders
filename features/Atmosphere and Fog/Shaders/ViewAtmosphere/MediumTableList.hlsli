// The handle tables of the shared volume's programs, in order and by the shaders' names. C++ (ViewAtmosphereVolume) includes this
// file too, so keep it to these two macros.
#define VIEW_ATMOSPHERE_INJECT_TABLE(X) \
	X(LinearSampler)                    \
	X(ShadowSampler)                    \
	X(MediumHistory)                    \
	X(DirectionalShadowMap)             \
	X(MediumMsLut)                      \
	X(FarthestDepth)                    \
	X(MediumSource)                     \
	X(ViewAtmosphereData)               \
	X(TexTrLut)                         \
	X(TexDiskPhaseLut)                  \
	X(TexShadowVolume)                  \
	X(MeanProfile)                      \
	X(TexCloudDiffuseTransport)         \
	X(ShadowHeightTexture)              \
	X(CloudShadowsTexture)              \
	X(EnvIBLTexture)                    \
	X(SkyIBLTexture)                    \
	X(MediumEnvironment)                \
	X(SkylightingProbeArray)            \
	X(lights)                           \
	X(lightList)                        \
	X(lightGrid)                        \
	X(LocalShadows)                     \
	X(LocalShadowMaps)                  \
	X(EngineLocalShadowMaps)

#define VIEW_ATMOSPHERE_INTEGRATE_TABLE(X) \
	X(MediumSource)                        \
	X(IntegratedLuminance)                 \
	X(IntegratedTransmittance)             \
	X(ViewAtmosphereData)                  \
	X(SkylightingProbeArray)
