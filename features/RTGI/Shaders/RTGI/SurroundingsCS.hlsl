#include "RTGI/Resources.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "RTGI/Reflections.hlsli"

ORG_HEADER_UAV(RWTexture2DArray<float4>, SurroundingsRW, 0)

// What the probes around the camera see from where it stands
[numthreads(8, 8, 1)] void main(uint3 texel : SV_DispatchThreadID) {
	float2 size;
	float faces;
	SurroundingsRW.GetDimensions(size.x, size.y, faces);
	float4 light = RTGI::ReflectProbes(FrameBuffer::CameraPosAdjust.xyz, 0.0, 0.0, RTGI::CubeDirection(texel, size.x), 0.0);
	SurroundingsRW[texel] = float4(ColorManagement::LinearToScene(light.rgb), light.w);
}
