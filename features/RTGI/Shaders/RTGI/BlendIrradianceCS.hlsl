#include "Common/Color.hlsli"
#include "RTGI/SplitSky.hlsli"

StructuredBuffer<uint2> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint2> PreviousRays : register(t2);
RWTexture2D<float4> IrradianceRW : register(u0);
RWTexture2D<float4> IrradianceSumRW : register(u1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u2);
RWStructuredBuffer<float4> ProbeDataRW : register(u3);
RWStructuredBuffer<float> ProbeVariabilityRW : register(u4);
RWStructuredBuffer<uint> EventsRW : register(u5);
RWTexture2D<float4> BroadRW : register(u6);  // Radiance without the sky's, and in w the sky's visibility
RWTexture2D<float4> BroadSumRW : register(u7);

groupshared float3 GroupTexels[RTGI::IRRADIANCE_TILE * RTGI::IRRADIANCE_TILE];
groupshared float4 GroupBroad[RTGI::IRRADIANCE_TILE * RTGI::IRRADIANCE_TILE];
groupshared float3 GroupTowards[RTGI::FIRST_RAYS];  // New rays, then the ones they replace
groupshared uint2 GroupRays[RTGI::FIRST_RAYS];

namespace RTGI
{
	void Blend(uint entry, uint2 local, uint index)
	{
		uint item = TraceList[entry].x, cycle = TraceList[entry].y;
		uint probe = item & 0xFFFFFF, slice = item >> 24;
		bool full = entry < FullCount;
		uint2 texel = ProbeTile(probe) * IRRADIANCE_TILE + local;

		// Probes with changing light keep less history. ProbeVariability compares the fixed rays with their last values,
		// which only differ by real changes and the noise of the bounced light
		static const float CHANGE_NOISE = 0.1;
		static const float CHANGE_SCALE = 0.5;       // Beyond the noise, at which no history is kept
		static const float CHANGE_RATE = 0.5;        // Share of a new value in the average
		static const float CHANGE_LIMIT = 0.4;       // Above this average, the whole probe is traced again
		static const float BRIGHTNESS_CHANGE = 1.0;  // Larger steps of a texel are damped
		float variability = full ? 0.0 : ProbeVariabilityRW[probe];
		float unchanged = 1.0 - saturate((abs(variability) - CHANGE_NOISE) / CHANGE_SCALE);
		uint info = ProbeInfoRW[probe];
		float hysteresis = ProbeHysteresis(info) * unchanged;
		uint count = EntryRayCount(entry);
		if (index < (full ? count : 2 * count)) {
			bool old = index >= count;
			uint j = old ? index - count : index, ray = EntryRay(entry, slice, j);
			GroupTowards[index] = RayDirection(ray, CycleRotation(old ? cycle - 1 : cycle));
			GroupRays[index] = old ? PreviousRays[(entry - FullCount) * SLICE_RAYS + j] : Rays[probe * RAYS_PER_PROBE + ray];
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
			bool more = false;  // A new probe's missing rays are filled in: take the result without blending
			[loop] for (uint j = 0; j < count; j++)
			{
				bool stays = FixedRay(EntryRay(entry, slice, j));
				float weight = max(dot(texelDirection, GroupTowards[j]), 0.0);
				float4 now = UnpackRay(GroupRays[j]);
				if (now.w > 0.0) {  // Not a back face
					sum += weight * float4(now.rgb, 1.0);
					broadSum += weight * SplitSky(now);
				}
				backfaces += stays && now.w < 0.0 ? 1 : 0;
				if (!full) {
					float4 before = UnpackRay(GroupRays[count + j]);
					if (before.w != 0.0) {
						weight = max(dot(texelDirection, GroupTowards[count + j]), 0.0);
						if (before.w > 0.0) {
							sum -= weight * float4(before.rgb, 1.0);
							broadSum -= weight * SplitSky(before);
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
				if (length(delta) > BRIGHTNESS_CHANGE)
					delta *= 0.25;  // Spreads large changes over several updates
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

		// One thread updates the probe's state
		if (index != IRRADIANCE_TILE + 1)
			return;
		backfaces = backfaces * int(FIXED_RAY_STRIDE) + (full ? 0 : int(info & PROBE_BACKFACES));
		// A full trace after a relocation or a change keeps the fade-in progress
		uint faded = (info >> PROBE_FADE_SHIFT) & PROBE_FADE;
		// Fine probes fade in slowly: the coarse grid covers for them and has converged longer
		uint fadeStep = FadeStep < PROBE_FADE && ProbeCell[probe] >= GRID_PLACES ? 1 : FadeStep;
		faded = info & PROBE_TRACED ? min(faded + (full ? 0 : fadeStep), PROBE_FADE) : fadeStep;
		uint age = full ? 0 : uint(min(float(info >> PROBE_AGE_SHIFT) * unchanged + 1.0, min(LongestHistory, float(PROBE_LONGEST_AGE))));
		ProbeInfoRW[probe] = uint(clamp(backfaces, 0, int(RAYS_PER_PROBE))) | PROBE_TRACED | (info & (PROBE_INACTIVE | (PROBE_SHELTER << PROBE_SHELTER_SHIFT))) | (faded << PROBE_FADE_SHIFT) | (age << PROBE_AGE_SHIFT);
		if (!full && FixedRay(slice)) {
			// Relative to at least half the mean radiance, so that dim rays do not trigger a change
			float seen = Color::RGBToLuminance(sum.rgb) / max(sum.w, 1e-4) * float(SLICE_RAYS);
			float brightest = max(max(newLuminance, oldLuminance), 0.5 * seen);
			float change = brightest > 1e-6 ? (newLuminance - oldLuminance) / brightest : 0.0;
			variability = lerp(variability, change, CHANGE_RATE);
			if (abs(variability) > CHANGE_LIMIT) {
				uint slot;
				InterlockedAdd(EventsRW[0], 1, slot);
				if (slot < MAX_EVENTS)
					EventsRW[slot + 1] = probe | (EVENT_RETRACE << 24);
				variability = 0.0;
				// Resets the move counter, so that it may relocate again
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
