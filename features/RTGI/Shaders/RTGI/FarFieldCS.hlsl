#define WITHOUT_FAR_FIELD
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "RTGI/Reflections.hlsli"

RWTexture2DArray<float4> FarFieldRW : register(u0);

// Renders the probes' light around the camera into a small cube map, see FarField.hlsli
[numthreads(8, 8, 1)] void main(uint3 texel : SV_DispatchThreadID) {
	texel.z = (texel.z + RTGI::Frame) % 6;  // The next face in each frame
	float2 size;
	float faces;
	FarFieldRW.GetDimensions(size.x, size.y, faces);
	float4 light = RTGI::ReflectProbes(FrameBuffer::CameraPosAdjust.xyz, 0.0, 0.0, RTGI::CubeDirection(texel, size.x), 0.0);
	FarFieldRW[texel] = float4(ColorManagement::LinearToScene(light.rgb), light.w);
}
