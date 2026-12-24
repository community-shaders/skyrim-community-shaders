// The cloud programs' constants, as Common/ConstantFields.hlsli's field lists. HLSL (Volumetrics.cs.hlsl) and C++
// (PhysicalSky::VolumetricCloudCB) both include this file, so keep it to these macros.
#define PHYSSKY_CLOUD_MS_CALIBRATION 49

// VolumetricCloudData: what the shader reads as VolumetricCloudBuffer[0].
#define PHYSSKY_CLOUD_DATA_FIELDS(M, A)                                                                       \
	M(float, rayMarchRange)                                                                                   \
	M(float, shadowVolumeRange)                                                                               \
	M(float, marchStepScale)                                                                                  \
	M(uint, cloudFrameIndex)                                                                                  \
	M(float2, rcpFrameDim)                                                                                    \
	M(float2, activeFrameDim)                                                                                 \
	M(float2, lowFrameDim)                                                                                    \
	M(float2, previousFrameDim)                                                                               \
	M(float3, dirlightDir)                                                                                    \
	M(float, bottomZ)                                                                                         \
	M(float3, previousCamera)                                                                                 \
	M(float, planetRadius)                                                                                    \
	M(float, lowestCloudAltitude)                                                                             \
	M(float, highestCloudAltitude)                                                                            \
	M(float, lowCloudBaseAltitude)                                                                            \
	M(float, lowCloudTopAltitude)                                                                             \
	M(float, lowCloudTraceBottomAltitude)                                                                     \
	M(float, lowCloudTraceTopAltitude)                                                                        \
	M(float, cloudCurvatureRadius)                                                                            \
	M(float, cloudEvolutionDelta)                                                                             \
	M(float, shadowVolumeBottom)                                                                              \
	M(float, shadowVolumeTop)                                                                                 \
	M(uint, historyValid)                                                                                     \
	M(uint, cirrusEnabled)                                                                                    \
	M(float2, lowNdfFrequency)                                                                                \
	M(float2, noiseWindOffset)                                                                                \
	M(float2, cloudWindDelta)                                                                                 \
	M(float2, cloudShapeShear)                                                                                \
	M(float2, previousShapeShear)                                                                             \
	M(float2, cirrusWindOffset)                                                                               \
	M(float2, cirrusWindDelta)                                                                                \
	M(float, cirrusAltitude)                                                                                  \
	M(float, cirrusUvInvSize)                                                                                 \
	M(float, cirrusDensityScale)                                                                              \
	M(float, cirrusLightThickness)                                                                            \
	M(float, phaseForwardG)                                                                                   \
	M(float, phaseBackwardG)                                                                                  \
	M(float, lowDensityScale)                                                                                 \
	M(float, coverageBottomPower)                                                                             \
	M(float, coverageHeightRange)                                                                             \
	M(float, bottomDensityPower)                                                                              \
	M(float, bottomDensityWidth)                                                                              \
	M(float, topExpansion)                                                                                    \
	M(float, scatterDensityThreshold)                                                                         \
	M(float, scatterDensityPower)                                                                             \
	M(float, cloudLightingScale)                                                                              \
	M(float, sunExtinction)                                                                                   \
	M(float, viewExtinction)                                                                                  \
	M(float, ambientStrength)                                                                                 \
	M(float, msAlbedo)                                                                                        \
	M(float, msStrength)                                                                                      \
	M(float, msBoundaryWidth)                                                                                 \
	M(float, msTransportExtinction)                                                                           \
	M(float4, cloudEvolution)                                                                                 \
	M(RowMatrix, previousViewProj)                                                                            \
	M(float4, ndfBoundaryRect)                                                                                \
	M(float4, localNdfRect)                                                                                   \
	M(float4, localNdfAltitude)                                                                               \
	M(float4, localNdfAuxiliary)                                                                              \
	M(float4, lowCloudPhase)                                                                                  \
	M(uint, stormCount)                                                                                       \
	M(uint, voxelCount)                                                                                       \
	M(float2, voxelAltitude)                                                                                  \
	M(uint, skipShapeNoise)                                                                                   \
	M(uint, useVoxelNoise)                                                                                    \
	M(float2, noisePadding) /* previous curvature radius, weather-history refresh weight */                   \
	M(float4, middleLayer)  /* bottom and top (game units), extinction per metre, weather UV per game unit */ \
	M(float4, middleShape)  /* edge softness, reserved, detail UV per game unit, 3D detail */

// What follows it in the same buffer.
#define PHYSSKY_CLOUD_TRACE_FIELDS(M, A)                                                                             \
	A(float4, msCalibration, PHYSSKY_CLOUD_MS_CALIBRATION)                                                           \
	M(float4, middleCells)     /* frequency, Ac modulation, As modulation, warp */                                   \
	M(float4, middleBands)     /* world wave vector (cycles per game unit), bend (wavelengths), organization */      \
	M(float4, middleBandShape) /* thickness contrast, displacement (game units), wavelength (game units), enabled */ \
	M(uint, cloudTraceScale)                                                                                         \
	M(uint, cloudAmbientSHOnly)                                                                                      \
	M(uint, cloudCascadeShadows)                                                                                     \
	M(uint, qualityPadding)

#define PHYSSKY_CLOUD_CONSTANT_FIELDS(M, A) \
	PHYSSKY_CLOUD_DATA_FIELDS(M, A)         \
	PHYSSKY_CLOUD_TRACE_FIELDS(M, A)
