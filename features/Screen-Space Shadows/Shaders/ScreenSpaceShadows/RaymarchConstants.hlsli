// One raymarch dispatch's values. Included by RaymarchCS.hlsl and Features/ScreenSpaceShadows.h.
struct RaymarchConstants
{
	// From Bend::BuildDispatchList():
	float4 LightCoordinate;  // DispatchList::LightCoordinate_Shader
	int2 WaveOffset;         // DispatchData::WaveOffset_Shader

	float FarDepthValue;   // the depth buffer's value at the far clip plane, from the projection matrix
	float NearDepthValue;  // the same at the near clip plane

	float2 InvDepthTextureSize;  // from pixel coordinates to UVs of DepthTexture
	float2 Padding;

	float SurfaceThickness;
	float BilinearThreshold;
	float ShadowContrast;
};
