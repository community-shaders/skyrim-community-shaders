
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

cbuffer PerFrameCB : register(b0)
{
	float2 PosOffset;   // cell origin in camera space
	uint2 ArrayOrigin;  // xy: array origin (clipmap wrapping)

	int2 ValidMargin;
	float TimeDelta;
	uint BoundingBoxCount;

	float CameraHeightDelta;
}

struct BoundingBoxPacked
{
	float2 MinExtent;
	float2 MaxExtent;
	uint IndexStart;
	uint IndexEnd;
	float2 pad0;
};

StructuredBuffer<BoundingBoxPacked> CollisionBoundingBoxes : register(t0);

StructuredBuffer<float4> CollisionInstances : register(t1);

RWTexture2D<float4> Collision : register(u0);
RWTexture2D<unorm float> CollisionTileMask : register(u1);

groupshared BoundingBoxPacked SharedBoundingBoxes[64];
groupshared uint SharedTileActive;

[numthreads(8, 8, 1)] void main(
	uint3 groupId : SV_GroupID, uint3 dispatchThreadId : SV_DispatchThreadID, uint3 groupThreadId : SV_GroupThreadID, uint groupIndex : SV_GroupIndex) {
	if (groupIndex == 0)
		SharedTileActive = 0;
	if (groupIndex < BoundingBoxCount)
		SharedBoundingBoxes[groupIndex] = CollisionBoundingBoxes[groupIndex];

	GroupMemoryBarrierWithGroupSync();

	const uint TEXTURE_SIZE = 512;
	const float WORLD_SIZE = 4096;
	float2 ZRANGE = float2(2048.0, -2048.0);
	// ProceduralAnimation has decayed by this height gap, about 13 seconds after contact.
	// A 256-unit instance then moves at most about 0.05 units.
	const float RECOVERED_GAP = 1320.0;

	uint2 cellID = uint2(max(int2(dispatchThreadId.xy) - ArrayOrigin, 0) % TEXTURE_SIZE);

	float2 cellCentreMS = cellID + 0.5 - TEXTURE_SIZE / 2;
	cellCentreMS = cellCentreMS / TEXTURE_SIZE * WORLD_SIZE + PosOffset.xy;

	// Newly exposed clipmap texels must not reuse stale collision.
	uint2 validMin = (uint2)max(0, ValidMargin.xy);
	uint2 validMax = TEXTURE_SIZE - 1 + (uint2)min(0, ValidMargin.xy);
	bool isValid = all(cellID >= validMin) && all(cellID <= validMax);

	float2 collision = float2(ZRANGE.x, ZRANGE.x + RECOVERED_GAP);
	float2 previousCollision = collision;

	float2 fadeRate = TimeDelta * 100 * float2(0.01, 1.0);

	if (isValid) {
		previousCollision = Collision[dispatchThreadId.xy].xy;
		previousCollision = lerp(ZRANGE.x, ZRANGE.y, previousCollision);

		// Keep stored heights relative to the current camera.
		previousCollision += CameraHeightDelta;

		collision = previousCollision + fadeRate;
	}

	for (uint i = 0; i < BoundingBoxCount; i++) {
		BoundingBoxPacked boundingBox = SharedBoundingBoxes[i];
		if (all(cellCentreMS >= boundingBox.MinExtent && cellCentreMS <= boundingBox.MaxExtent)) {
			for (uint j = boundingBox.IndexStart; j < boundingBox.IndexEnd; j++) {
				float4 collisionInstance = CollisionInstances[j];
				float radius = collisionInstance.w;
				if (collisionInstance.z - radius < collision.y) {
					float dist = distance(collisionInstance.xy, cellCentreMS);
					if (dist < radius) {
						// Use the lower sphere surface at this texel.
						float heightFromCenter = sqrt(radius * radius - dist * dist);
						float height = collisionInstance.z - heightFromCenter;

						collision.x = min(collision.x, height);

						if (height < collision.y) {
							collision.y = height;
						}
					}
				}
			}
		}
	}

	// Heights shift with the camera, but their gap does not.
	if (min(collision.y - collision.x, previousCollision.y - previousCollision.x) < RECOVERED_GAP)
		InterlockedOr(SharedTileActive, 1u);

	collision = (collision - ZRANGE.x) / (ZRANGE.y - ZRANGE.x);
	previousCollision = (previousCollision - ZRANGE.x) / (ZRANGE.y - ZRANGE.x);

	Collision[dispatchThreadId.xy] = float4(collision, previousCollision);

	GroupMemoryBarrierWithGroupSync();

	if (groupIndex == 0)
		CollisionTileMask[groupId.xy] = SharedTileActive ? 1.0 : 0.0;
}