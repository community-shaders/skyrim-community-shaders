// Screen Space GI's per-frame constants, as Common/ConstantFields.hlsli's field list. HLSL (common.hlsli) and C++
// (ScreenSpaceGI::SSGICB) both include this file, so keep it to this macro.
#define SSGI_CONSTANT_FIELDS(M, A)   \
	M(RowMatrix, PrevInvViewMat)     \
	M(float4, NDCToViewMul)          \
	M(float4, NDCToViewAdd)          \
	M(float2, TexDim)                \
	M(float2, RcpTexDim)             \
	M(float2, FrameDim)              \
	M(float2, RcpFrameDim)           \
	M(float, pad0)                   \
	M(uint, NumSlices)               \
	M(uint, NumSteps)                \
	M(float, MinScreenRadius)        \
	M(float, AORadius)               \
	M(float, GIRadius)               \
	M(float, EffectRadius)           \
	M(float, Thickness)              \
	M(float2, DepthFadeRange)        \
	M(float, DepthFadeScaleConst)    \
	M(float, GISaturation)           \
	M(float, GIDistanceCompensation) \
	M(float, GICompensationMaxDist)  \
	M(float, pad1)                   \
	M(float, AOPower)                \
	M(float, GIStrength)             \
	M(float, DepthDisocclusion)      \
	M(float, NormalDisocclusion)     \
	M(uint, MaxAccumFrames)          \
	M(float, BlurRadius)             \
	M(float, DistanceNormalisation)  \
	M(float2, pad)
