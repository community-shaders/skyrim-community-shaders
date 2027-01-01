// The draw has no index buffer: the vertex stage derives each vertex from SV_VertexID in an index buffer's order.
#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define CLOUD_BOUNDARY_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float2>, CloudHeight, 0) X(SRV, Texture2D<float3>, CloudModeling, 1) X(SAMPLER, SamplerState, FieldSampler, 0) X(EXTERN_LATCH, CloudBoundaryData, CloudBoundaryFrame, 0)
ORG_PUSH_BLOCK(CLOUD_BOUNDARY_RESOURCES(ORG_HANDLE))

#include "Common/FrameBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/PhysicalSky/CloudGeometry.hlsli"
#include "PhysicalSky/CloudMotion.hlsli"
#include "PhysicalSky/CloudPhase.hlsli"

#define CLOUD_BOUNDARY_FIELDS(M, A) M(float4, gridOriginSpacing) M(float4, fieldFrequencyWind) M(float4, shearAltitude) M(float4, evolution) M(float4, frameDimensions) M(float, cloudCurvatureRadius) M(float, bottomZ) M(uint, gridCellCount) M(uint, cloudFrameIndex) M(float4, localRect) M(float4, localAltitude) M(uint, traceScale)

ORG_GLOBAL_LATCH_BEGIN(CloudBoundaryData, CloudBoundaryParameters, 0)
CLOUD_BOUNDARY_FIELDS(ORG_GLOBAL_MEMBER, ORG_GLOBAL_ARRAY)
ORG_GLOBAL_LATCH_END(CloudBoundaryData, CloudBoundaryFrame, 0)
#define ORG_GLOBAL_LATCH CloudBoundaryFrame
CLOUD_BOUNDARY_FIELDS(ORG_GLOBAL_STATIC, ORG_GLOBAL_STATIC_ARRAY)
#undef ORG_GLOBAL_LATCH

CLOUD_BOUNDARY_RESOURCES(ORG_RESOURCE)

struct BoundaryVertex
{
	float4 position: SV_Position;
	float viewDepth: TEXCOORD0;
	nointerpolation uint lowerBoundary: TEXCOORD1;
};

float2 FieldUv(float2 worldXY)
{
	return CloudFieldPosition((worldXY - fieldFrequencyWind.zw) * GAME_UNIT_TO_M, evolution.xy) * (fieldFrequencyWind.xy / GAME_UNIT_TO_M) + 0.5;
}

BoundaryVertex vertexMain(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)
{
	const uint rowLength = gridCellCount + 1u;
	// Cell by cell, each as v, v + 1, next, v + 1, next + 1, next with next one row up.
	// The masks hold each corner's x and y step.
	const uint cell = vertexId / 6u;
	const uint corner = vertexId - cell * 6u;
	const uint cellY = cell / gridCellCount;
	vertexId = cellY * rowLength + (cell - cellY * gridCellCount) + ((0x1Au >> corner) & 1u) + ((0x34u >> corner) & 1u) * rowLength;
	const float2 worldXY = float2(vertexId % rowLength, vertexId / rowLength) * gridOriginSpacing.zw + gridOriginSpacing.xy;
	const float2 heights = saturate(CloudHeight.SampleLevel(FieldSampler, FieldUv(worldXY), 0));
	const float lower = heights.x - 0.02;
	const float heightRange = shearAltitude.w - shearAltitude.z;
	float altitude = shearAltitude.z + heightRange * lower;
	[branch] if (instanceId == 0u)
	{
		const float topType = CloudModeling.SampleLevel(FieldSampler, FieldUv(worldXY), 0).g;
		const float upstream = CloudModeling.SampleLevel(FieldSampler, FieldUv(worldXY) - shearAltitude.xy * 60.0 * fieldFrequencyWind.xy, 0).g;
		const float thicknessScale = max(0.2, pow(saturate(max(topType, upstream)), 0.1));
		altitude += heightRange * thicknessScale * (heights.y - lower);
	}
	// Enclose complete neighboring cells so small authored patches cannot fall between vertices.
	const float2 localUv = (worldXY * GAME_UNIT_TO_M - localRect.xy) * localRect.zw;
	const float2 margin = (gridOriginSpacing.zw + abs(shearAltitude.xy) * 61.0) * GAME_UNIT_TO_M * localRect.zw;
	if (localAltitude.z > 0.0 && all(localUv >= -margin) && all(localUv <= 1.0 + margin)) {
		const float bottom = localAltitude.y > 0.0 ? min(shearAltitude.z, localAltitude.x / GAME_UNIT_TO_M) : shearAltitude.z;
		const float top = localAltitude.y > 0.0 ? max(shearAltitude.w, (localAltitude.x + localAltitude.y) / GAME_UNIT_TO_M) : shearAltitude.w;
		altitude = instanceId == 0u ? top : bottom;
	}
	const float2 relativeXY = worldXY - FrameBuffer::CameraPosAdjust.xy;
	const float curvatureMargin = instanceId == 0u ? dot(gridOriginSpacing.zw, gridOriginSpacing.zw) / (4.0 * cloudCurvatureRadius) : 0.0;
	const float height = altitude - CloudCurvatureOffset(relativeXY, cloudCurvatureRadius) + curvatureMargin;
	const float3 relative = float3(relativeXY, bottomZ + height - FrameBuffer::CameraPosAdjust.z);
	BoundaryVertex output;
	output.position = mul(FrameBuffer::CameraViewProj, float4(relative, 1));
	output.viewDepth = mul(FrameBuffer::CameraView, float4(relative, 1)).z;
	output.lowerBoundary = instanceId;
	const float stride = 4.0 * traceScale;
	const float2 phase = CloudPhaseOffset(cloudFrameIndex) * traceScale;
	const float2 scale = frameDimensions.xy / (stride * frameDimensions.zw);
	const float2 offset = (scale - 1.0 + (stride - 1.0 - 2.0 * phase) / (stride * frameDimensions.zw)) * float2(1, -1);
	output.position.xy = output.position.xy * scale + output.position.w * offset;
	// The clouds use the active low-resolution rectangle at the top left of the target, so shrink the frame onto it.
	const float2 area = frameDimensions.zw / floor((frameDimensions.xy + 3.0) / 4.0);
	output.position.xy = (output.position.xy + output.position.w * float2(1, -1)) * area - output.position.w * float2(1, -1);
	// Cloud boundaries extend beyond the scene projection's far plane.
	output.position.z = output.position.w * 0.5;
	return output;
}

float4 pixelMain(BoundaryVertex input, bool frontFace : SV_IsFrontFace) : SV_Target0
{
	const bool entering = frontFace != (input.lowerBoundary != 0u);
	const float depthKm = abs(input.viewDepth) * GAME_UNIT_TO_M * 0.001;
	const float empty = asfloat(0x7f7fffffu);
	return entering ? float4(depthKm, 0.0, empty, 0.0) : float4(empty, -depthKm, depthKm, 0.0);
}
