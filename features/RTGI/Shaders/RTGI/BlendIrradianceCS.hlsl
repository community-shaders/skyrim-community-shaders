#include "Common/Color.hlsli"
#include "RTGI/Common.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint> ProbeInfo : register(t2);
StructuredBuffer<float> ProbeAge : register(t3);        // Seconds since the last update
RWTexture2D<unorm float4> IrradianceRW : register(u0);  // Light, and in the right half its gradients

groupshared float3 GroupTexels[RTGI::IRRADIANCE_TILE * RTGI::IRRADIANCE_TILE];
groupshared float3 GroupGradients[RTGI::IRRADIANCE_TILE * RTGI::IRRADIANCE_TILE];
groupshared float3 GroupTowards[RTGI::RAYS_PER_PROBE];
groupshared float4 GroupRays[RTGI::RAYS_PER_PROBE];
groupshared float3 GroupPlanes[RTGI::RAYS_PER_PROBE];

namespace RTGI
{
	static const uint THREADS = IRRADIANCE_TILE * IRRADIANCE_TILE;

	// The share of its history that a texel keeps. It follows a large darkening at once, and a sudden brightening slowly, as
	// that may come from a few bright rays. The limits are those of the DDGI SDK, whose map holds the fifth root of half the
	// mean light
	float TexelHistory(uint info, float3 value, float3 previous, float seconds)
	{
		static const float DARKENING = 0.25, FASTER = 0.75, BRIGHTENING = 0.10, SLOWER = 0.25;
		float3 change = (value - previous) * pow(0.5 * MOST_IRRADIANCE, 1.0 / IRRADIANCE_GAMMA);
		float kept = any(previous) ? Hysteresis : 0.0, least = any(previous) ? LIGHT_KEPT : 0.0;
		if (min(change.r, min(change.g, change.b)) < -DARKENING) {
			kept = max(kept - FASTER, 0.0);
			least = 0.0;
		}
		if (Color::RGBToLuminance(change) > BRIGHTENING)
			kept = 1.0 - SLOWER * (1.0 - kept);
		return History(info, kept, seconds, least);
	}

	void Blend(uint entry, uint2 local, uint index)
	{
		uint probe = ListedProbe(TraceList[entry]), count = RayCount(TraceList[0]), info = ProbeInfo[probe];
		uint2 texel = ProbeTile(probe) * IRRADIANCE_TILE + local;
		[loop] for (uint ray = FirstLight(count) + index; ray < count; ray += THREADS)
		{
			GroupTowards[ray] = RayDirection(ray, count);
			uint2 stored = Rays[entry * count + ray];
			GroupRays[ray] = UnpackRay(stored);
			GroupPlanes[ray] = UnpackPlane(stored);
		}
		GroupMemoryBarrierWithGroupSync();

		int2 inner = int2(local) - 1;
		bool inside = all(inner >= 0) && all(inner < int(IRRADIANCE_TEXELS));
		uint2 gradientTexel = texel + uint2(POOL_ACROSS * IRRADIANCE_TILE, 0);
		float3 value = 0.0, gradient = 0.5;
		[branch] if (inside)
		{
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(IRRADIANCE_TEXELS) * 2.0 - 1.0);
			float4 sum = 0.0;
			float2 beyond = 0.0;  // Brightness and weight of the rays that hit nothing
			uint i;
			[loop] for (i = FirstLight(count); i < count; i++)
			{
				float4 light = GroupRays[i];
				float weight = max(dot(texelDirection, GroupTowards[i]), 0.0);
				sum += light.w > 0.0 ? weight * float4(light.rgb, 1.0) : 0.0;  // Back faces are left out
				beyond += Missed(light.w) ? weight * float2(Color::RGBToLuminance(light.rgb), 1.0) : 0.0;
			}
			float3 mean = sum.rgb / max(sum.w, 1e-4);
			value = EncodeLight(mean);

			// The gradient of the logarithm of the light. It is the sum of what each patch of surface that a ray hit adds to the
			// light, n.w m.-w / r^2 with the direction w and the normals n of the texel and m of the patch, derived by the position.
			// What grows covers the sky, so only the difference to the sky's light counts. Among hits alone any reference gives
			// the same sum, and the mean gives the least noise. For an endless plane the two terms cancel out. Therefore planes
			// close to the probe are faded out as a whole, as a limit for each term would leave a remainder
			static const float NEAREST = 0.25;  // Spacings
			float brightness = max(Color::RGBToLuminance(mean), 1e-6);
			float spacing = GridSpacing(ProbeGrid(info));
			float covered = beyond.y > 0.0 ? beyond.x / beyond.y : brightness;
			float3 slope = 0.0;
			[loop] for (i = FirstLight(count); i < count; i++)
			{
				float4 light = GroupRays[i];
				float facing = dot(texelDirection, GroupTowards[i]);
				if (light.w > 0.0 && facing > 0.0 && !Missed(light.w)) {
					float range = light.w / spacing, height = -dot(GroupPlanes[i], GroupTowards[i]) * range;
					slope += (Color::RGBToLuminance(light.rgb) - covered) * saturate(height / NEAREST) *
					         ((4.0 * facing * GroupTowards[i] - texelDirection) / range + facing * GroupPlanes[i] / max(height, 1e-4));
				}
			}
			gradient = saturate(slope / (max(sum.w, 1e-4) * brightness * MOST_GRADIENT) * 0.5 + 0.5);

			float3 previous = IrradianceRW[texel].rgb;
			float history = TexelHistory(info, value, previous, ProbeAge[probe]);
			value = StoreUnorm10(lerp(value, previous, history), texel);
			gradient = StoreUnorm10(lerp(gradient, IrradianceRW[gradientTexel].rgb, history), gradientTexel);
		}
		GroupTexels[index] = value;
		GroupGradients[index] = gradient;
		GroupMemoryBarrierWithGroupSync();
		if (!inside) {
			uint2 source = BorderSource(int2(local), int(IRRADIANCE_TEXELS));
			value = GroupTexels[source.y * IRRADIANCE_TILE + source.x];
			gradient = GroupGradients[source.y * IRRADIANCE_TILE + source.x];
		}
		if (entry < MOST_RAYS / count && !(info & PROBE_INACTIVE)) {
			IrradianceRW[texel] = float4(value, 1.0);
			IrradianceRW[gradientTexel] = float4(gradient, 1.0);
		}
	}
}

// Averages the light of a probe's rays over the hemisphere around each texel's direction, and finds out how it changes with
// the position
[numthreads(RTGI::IRRADIANCE_TILE, RTGI::IRRADIANCE_TILE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	RTGI::Blend(groupID.x, local.xy, index);
}
