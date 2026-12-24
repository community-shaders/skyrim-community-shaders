#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

StructuredBuffer<uint2> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u0);
RWStructuredBuffer<float4> ProbeDataRW : register(u1);
RWStructuredBuffer<uint> EventsRW : register(u2);

namespace RTGI
{
	void Report(uint probe, uint event)
	{
		uint slot;
		InterlockedAdd(EventsRW[0], 1, slot);
		if (slot < MAX_EVENTS)
			EventsRW[slot + 1] = probe | (event << 24);
	}

	// Keeps how much of the rain reaches a probe: the share of open sky among its rays towards where the rain comes from
	void Shelter(uint entry, uint probe, uint cycle)
	{
		static const float CONE = 8.0;  // Cosine power
		float4 rotation = CycleRotation(cycle);
		float open = 0.0, sum = 0.0;
		[loop] for (uint ray = 0; ray < RAYS_PER_PROBE; ray++)
		{
			float range = UnpackRay(Rays[probe * RAYS_PER_PROBE + ray]).w;
			float weight = range != 0.0 ? pow(saturate(dot(RayDirection(ray, rotation), RainSource)), CONE) : 0.0;
			sum += weight;
			open += range >= 0.99 * MAX_RAY_DISTANCE ? weight : 0.0;
		}
		if (sum <= 0.0)
			return;
		uint info = ProbeInfoRW[probe];
		float reaches = SharedData::InInterior || SharedData::HideSky ? 0.0 : open / sum;
		// The rays turn from cycle to cycle: at the edge of a roof they do not always agree
		if (entry >= FullCount)
			reaches = lerp(float((info >> PROBE_SHELTER_SHIFT) & PROBE_SHELTER) / float(PROBE_SHELTER), reaches, 0.35);
		uint stored = uint(reaches * float(PROBE_SHELTER) + 0.5);
		ProbeInfoRW[probe] = (info & ~(PROBE_SHELTER << PROBE_SHELTER_SHIFT)) | (stored << PROBE_SHELTER_SHIFT);
	}

	// Moves a probe out of geometry and away from surfaces, and rests one that nothing can gather. It is judged
	// once all its rays come from where it stands: after a full trace, or its cycle's last slice, and not before
	// a cycle has passed since it moved. It moves only so often, or one between two surfaces would step to and
	// fro for ever, until a change of its light lets it look again.
	void Place(uint entry)
	{
		uint2 item = TraceList[entry];
		uint probe = item.x & 0xFFFFFF;
		uint state = asuint(ProbeDataRW[probe].w);
		uint moves = state >> 24;
		if (entry >= FullCount && (item.x >> 24) + 1 != SliceStride)
			return;
		Shelter(entry, probe, item.y);
		if (item.y < (state & 0xFFFFFF))
			return;

		uint cascade;
		ProbeStorage(probe, cascade);
		float spacing = CascadeOrigin[cascade].w;

		// Only by the rays that never turn, or it would not settle
		static const float4 UNUSED_ROTATION = float4(0.0, 0.0, 0.0, 1.0);
		uint traced = 0, backfaces = 0;
		float nearestBack = 1e30, nearestFront = 1e30, farthestFront = 0.0;
		uint backRay = 0, frontRay = 0, farRay = 0;
		bool near = false;
		[loop] for (uint ray = 0; ray < RAYS_PER_PROBE; ray += FIXED_RAY_STRIDE)
		{
			float range = UnpackRay(Rays[probe * RAYS_PER_PROBE + ray]).w;
			traced += range != 0.0 ? 1 : 0;
			if (range < 0.0) {
				backfaces++;
				if (-range < nearestBack) {
					nearestBack = -range;
					backRay = ray;
				}
			} else if (range > 0.0) {
				if (range < nearestFront) {
					nearestFront = range;
					frontRay = ray;
				}
				if (range > farthestFront) {
					farthestFront = range;
					farRay = ray;
				}
				// A surface within the cells around it
				float3 along = abs(RayDirection(ray, UNUSED_ROTATION));
				near = near || range * max(along.x, max(along.y, along.z)) <= spacing;
			}
		}
		if (traced == 0)
			return;

		bool inside = backfaces * 4 > traced;

		if (moves < MAX_MOVES) {
			float3 offset = ProbeDataRW[probe].xyz;
			float3 target = offset;
			if (inside) {
				// Out through the nearest wall
				target += RayDirection(backRay, UNUSED_ROTATION) * (nearestBack + 0.5 * MinFrontfaceDistance);
			} else if (nearestFront < MinFrontfaceDistance) {
				// Too near a surface: a step towards the open, if that leads away from it
				float3 open = RayDirection(farRay, UNUSED_ROTATION);
				if (dot(RayDirection(frontRay, UNUSED_ROTATION), open) <= 0.0)
					target += open * min(farthestFront, MinFrontfaceDistance / 0.3);
			} else {
				// Room to spare: back towards its grid point
				float moved = length(offset);
				if (moved > 0.0)
					target -= offset / moved * min(nearestFront - MinFrontfaceDistance, moved);
			}
			if (length(target) >= 0.45 * spacing)
				target = offset;  // Too far: it stays
			if (distance(target, offset) > 0.02 * spacing) {
				ProbeDataRW[probe] = float4(target, asfloat((item.y + 1) | ((moves + 1) << 24)));
				Report(probe, EVENT_RETRACE);
				return;
			}
		}

		uint info = ProbeInfoRW[probe];
		bool inactive = inside || !near;
		if (inactive != ((info & PROBE_INACTIVE) != 0)) {
			ProbeInfoRW[probe] = (info & ~PROBE_INACTIVE) | (inactive ? PROBE_INACTIVE : 0);
			Report(probe, inactive ? EVENT_INACTIVE : EVENT_ACTIVE);
		}
	}
}

[numthreads(16, 1, 1)] void main(uint entry : SV_DispatchThreadID) {
	if (entry < RTGI::FullCount + RTGI::SliceCount)
		RTGI::Place(entry);
}
