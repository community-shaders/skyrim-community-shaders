#include "Common/Color.hlsli"
#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

StructuredBuffer<uint2> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint2> PreviousRays : register(t2);
RWTexture2D<float4> IrradianceRW : register(u0);
RWTexture2D<float4> IrradianceSumRW : register(u1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u2);
RWStructuredBuffer<float4> ProbeDataRW : register(u3);
RWStructuredBuffer<float> ProbeVariabilityRW : register(u4);
RWStructuredBuffer<uint> EventsRW : register(u5);
RWTexture2D<float4> BroadRW : register(u6);  // Light but for the sky's, and the share of the sky in sight
RWTexture2D<float4> BroadSumRW : register(u7);

groupshared float3 GroupTexels[RTGI::IRRADIANCE_TILE * RTGI::IRRADIANCE_TILE];
groupshared float4 GroupBroad[RTGI::IRRADIANCE_TILE * RTGI::IRRADIANCE_TILE];
groupshared float3 GroupTowards[RTGI::FIRST_RAYS];  // The new rays, then those they replace
groupshared uint2 GroupRays[RTGI::FIRST_RAYS];

namespace RTGI
{
	// What a ray brings a rough reflection, which takes the sky's light from its cube map
	float4 BroadLight(float4 ray)
	{
		bool sky = ray.w >= 0.99 * MAX_RAY_DISTANCE && !(SharedData::InInterior || SharedData::HideSky);
		return sky ? float4(0.0, 0.0, 0.0, 1.0) : float4(ray.rgb, 0.0);
	}

	void Blend(uint entry, uint2 local, uint index)
	{
		uint item = TraceList[entry].x, cycle = TraceList[entry].y;
		uint probe = item & 0xFFFFFF, slice = item >> 24;
		bool full = entry < FullCount;
		uint2 texel = ProbeTile(probe) * IRRADIANCE_TILE + local;

		// A probe whose light changes keeps less of its past. The rays that never turn tell: any difference between
		// one's last value and its new one is a change of the light, but for the noise of the probes that light what
		// it hits
		static const float CHANGE_NOISE = 0.1;
		float variability = full ? 0.0 : ProbeVariabilityRW[probe];
		float unchanged = 1.0 - saturate((abs(variability) - CHANGE_NOISE) / VariabilityScale);
		uint info = ProbeInfoRW[probe];
		float hysteresis = ProbeHysteresis(info) * unchanged;
		uint count = EntryRayCount(entry);
		if (index < (full ? count : 2 * count)) {
			bool old = index >= count;
			uint j = old ? index - count : index, ray = EntryRay(entry, slice, j);
			GroupTowards[index] = RayDirection(ray, CycleRotation(old ? cycle - 1 : cycle));
			GroupRays[index] = old ? PreviousRays[(entry - FullCount) * SliceRays + j] : Rays[probe * RAYS_PER_PROBE + ray];
		}
		GroupMemoryBarrierWithGroupSync();
		int backfaces = 0;
		float newLuminance = 0.0, oldLuminance = 0.0;

		int2 inner = int2(local) - 1;
		bool inside = all(inner >= 0) && all(inner < int(IRRADIANCE_TEXELS));
		float3 value = 0.0;
		float4 sum = 0.0, broad = 0.0, broadSum = 0.0;
		if (inside) {
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(IRRADIANCE_TEXELS) * 2.0 - 1.0);
			if (!full) {
				sum = IrradianceSumRW[texel];
				broadSum = BroadSumRW[texel];
			}
			bool more = false;  // Rays a new probe did not have yet: it takes their light at once
			[loop] for (uint j = 0; j < count; j++)
			{
				bool stays = FixedRay(EntryRay(entry, slice, j));
				float weight = max(dot(texelDirection, GroupTowards[j]), 0.0);
				float4 now = UnpackRay(GroupRays[j]);
				if (now.w > 0.0) {  // Back faces have no say
					sum += weight * float4(now.rgb, 1.0);
					broadSum += weight * BroadLight(now);
				}
				backfaces += stays && now.w < 0.0 ? 1 : 0;
				if (!full) {
					float4 before = UnpackRay(GroupRays[count + j]);
					if (before.w != 0.0) {
						weight = max(dot(texelDirection, GroupTowards[count + j]), 0.0);
						if (before.w > 0.0) {
							sum -= weight * float4(before.rgb, 1.0);
							broadSum -= weight * BroadLight(before);
						}
						backfaces -= stays && before.w < 0.0 ? 1 : 0;
						if (stays && now.w > 0.0 && before.w > 0.0) {
							newLuminance += Color::RGBToLuminance(now.rgb);
							oldLuminance += Color::RGBToLuminance(before.rgb);
						}
					} else {
						more = true;
					}
				}
			}
			sum = max(sum, 0.0);
			IrradianceSumRW[texel] = sum;
			broadSum = max(broadSum, 0.0);
			BroadSumRW[texel] = broadSum;
			broad = broadSum / max(sum.w, 1e-4);
			value = pow(sum.rgb / max(sum.w, 1e-4), 1.0 / IRRADIANCE_GAMMA);
			if (!full && !more) {
				float3 previous = IrradianceRW[texel].rgb;
				float3 delta = value - previous;
				if (length(delta) > BrightnessThreshold)
					delta *= 0.25;  // Not in a single jump
				value = previous + (1.0 - hysteresis) * delta;
				broad = lerp(broad, BroadRW[texel], hysteresis);
			}
			value = StoreHalf(float4(value, 1.0), texel, uint2(item, cycle)).rgb;
			broad = StoreHalf(broad, texel, uint2(item, cycle));
		}
		GroupTexels[index] = value;
		GroupBroad[index] = broad;
		GroupMemoryBarrierWithGroupSync();
		if (!inside) {
			uint2 source = BorderSource(int2(local), int(IRRADIANCE_TEXELS));
			value = GroupTexels[source.y * IRRADIANCE_TILE + source.x];
			broad = GroupBroad[source.y * IRRADIANCE_TILE + source.x];
		}
		IrradianceRW[texel] = float4(value, 1.0);
		BroadRW[texel] = broad;

		// One thread keeps the probe's own state
		if (index != IRRADIANCE_TILE + 1)
			return;
		backfaces = backfaces * int(FIXED_RAY_STRIDE) + (full ? 0 : int(info & PROBE_BACKFACES));
		// Traced anew where it stands or after a step aside, it stays as far as it had come
		uint faded = (info >> PROBE_FADE_SHIFT) & PROBE_FADE;
		// One of the fine grid takes its time: until then the other stands in, and has long seen more
		uint fadeStep = FadeStep < PROBE_FADE && ProbeCell[probe] >= GRID_PLACES ? 1 : FadeStep;
		faded = info & PROBE_TRACED ? min(faded + (full ? 0 : fadeStep), PROBE_FADE) : fadeStep;
		uint age = full ? 0 : uint(min(float(info >> PROBE_AGE_SHIFT) * unchanged + 1.0, float(PROBE_LONGEST_AGE)));
		ProbeInfoRW[probe] = uint(clamp(backfaces, 0, int(RAYS_PER_PROBE))) | PROBE_TRACED | (info & (PROBE_INACTIVE | (PROBE_SHELTER << PROBE_SHELTER_SHIFT))) | (faded << PROBE_FADE_SHIFT) | (age << PROBE_AGE_SHIFT);
		if (!full && FixedRay(slice)) {
			// Against what its rays see on average: a dim one among the few does not count for much
			float seen = Color::RGBToLuminance(sum.rgb) / max(sum.w, 1e-4) * float(SliceRays);
			float brightest = max(max(newLuminance, oldLuminance), 0.5 * seen);
			float change = brightest > 1e-6 ? (newLuminance - oldLuminance) / brightest : 0.0;
			variability = lerp(variability, change, VariabilityRate);
			if (abs(variability) > VariabilityThreshold) {
				uint slot;
				InterlockedAdd(EventsRW[0], 1, slot);
				if (slot < MAX_EVENTS)
					EventsRW[slot + 1] = probe | (EVENT_RETRACE << 24);
				variability = 0.0;
				// It may look for a better place again
				float4 data = ProbeDataRW[probe];
				ProbeDataRW[probe] = float4(data.xyz, asfloat(asuint(data.w) & 0xFFFFFF));
			}
		}
		ProbeVariabilityRW[probe] = variability;
	}
}

[numthreads(RTGI::IRRADIANCE_TILE, RTGI::IRRADIANCE_TILE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	RTGI::Blend(groupID.x, local.xy, index);
}
