#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "RTGI/Reflections.hlsli"

RWTexture2DArray<float4> SurroundingsRW : register(u0);

// Renders the probes' light around the camera into a small cube map, see Surroundings.hlsli
[numthreads(8, 8, 1)] void main(uint3 texel : SV_DispatchThreadID) {
	float2 size;
	float faces;
	SurroundingsRW.GetDimensions(size.x, size.y, faces);
	float4 light = RTGI::ReflectProbes(FrameBuffer::CameraPosAdjust.xyz, 0.0, 0.0, RTGI::CubeDirection(texel, size.x), 0.0);
	SurroundingsRW[texel] = float4(ColorManagement::LinearToScene(light.rgb), light.w);
}
