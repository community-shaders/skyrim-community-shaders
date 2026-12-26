#include "Common/ColorManagement.hlsli"
#include "RTGI/Reflections.hlsli"
#include "RTGI/Screen.hlsli"
#include "RTGI/Shading.hlsli"

Texture2D<float3> IrradianceTexture : register(t14);
Texture2D<unorm float3> AlbedoTexture : register(t15);
Texture2D<unorm float> Masks2Texture : register(t16);  // Vertex occlusion, inverted
Texture2D<unorm float4> OcclusionTexture : register(t17);
RWTexture2D<float4> MainRW : register(u0);
RWStructuredBuffer<uint> CountsRW : register(u1);  // Pixels that match, are only on screen, only in the hierarchy, or sky in both

namespace RTGI
{
	static const uint VIEW_INSTANCES = 1;
	static const uint VIEW_ALBEDO = 2;
	static const uint VIEW_NORMALS = 3;
	static const uint VIEW_LIGHTING = 4;
	static const uint VIEW_COST = 5;
	static const uint VIEW_MATCH = 6;
	static const uint VIEW_IRRADIANCE = 7;
	static const uint VIEW_PROBES = 8;
	static const uint VIEW_PROBE_STATES = 9;
	static const uint VIEW_SCREEN_COLOR = 10;
	static const uint VIEW_OCCLUSION = 11;
	static const uint VIEW_REFLECTION = 12;

	float3 ProbeLight(uint probe, float3 normal)
	{
		float2 uv = AtlasUV(ProbeTile(probe), IRRADIANCE_TILE, IRRADIANCE_TEXELS, normal);
		return pow(max(IrradianceAtlas.SampleLevel(LinearClampSampler, uv, 0).rgb, 0.0), IRRADIANCE_GAMMA);
	}

	float3 ProbeStateColor(uint probe)
	{
		uint info = ProbeInfo[probe];
		bool inside = (info & PROBE_BACKFACES) > RAYS_PER_PROBE / 4;
		float3 color = any(ProbeData[probe].xyz != 0.0) ? float3(0.05, 0.25, 1.0) : float3(0.05, 1.0, 0.1);
		if (inside)
			color = float3(1.0, 0.0, 1.0);
		if (info & PROBE_INACTIVE)
			color = inside ? float3(1.0, 0.05, 0.05) : 0.35;
		if (!(info & PROBE_TRACED))
			color = float3(1.0, 0.8, 0.0);
		return color;
	}

	bool RayBox(float3 origin, float3 inverseDirection, float3 boxMin, float3 boxMax, float limit, out float enter)
	{
		float3 t0 = (boxMin - origin) * inverseDirection;
		float3 t1 = (boxMax - origin) * inverseDirection;
		float3 near = min(t0, t1), far = max(t0, t1);
		enter = max(max(near.x, near.y), max(near.z, 0.0));
		// Rounding must not lose a flat box
		return enter <= min(min(far.x, far.y), min(far.z, limit)) * 1.0000005;
	}

	// Walks a grid's cells along the view ray. A cell holds its probe whole: it moves at most 0.45 of a cell
	// and is drawn with a radius of 0.05
	void FindDrawn(float3 eye, float3 direction, bool fine, inout float limit, inout uint found, inout float3 foundNormal)
	{
		float3 inverse = InverseDirection(direction);
		int3 n = GridSize(fine), base = GridStart(fine);
		float spacing = GridSpacing(fine), radius = 0.05 * spacing;
		float enter;
		if (RayBox(eye, inverse, (float3(base) - 0.5) * spacing, (float3(base + n) - 0.5) * spacing, limit, enter)) {
			int3 cell = clamp(int3(floor((eye + direction * enter) / spacing + 0.5)), base, base + n - 1);
			int3 stepCell = int3(sign(inverse));
			float3 next = ((float3(cell) + 0.5 * float3(stepCell)) * spacing - eye) * inverse;
			float3 delta = spacing * abs(inverse);
			[loop] for (int i = 0; i < n.x + n.y + n.z; i++)
			{
				uint probe = FindProbe(cell, fine);
				float3 center = float3(cell) * spacing + ProbeData[probe].xyz;
				float3 toEye = eye - center;
				float b = dot(toEye, direction);
				float h = b * b - dot(toEye, toEye) + radius * radius;
				float t = -b - sqrt(max(h, 0.0));
				if (probe < POOL && h > 0.0 && t > 0.0 && t < limit) {
					limit = t;
					found = probe;
					foundNormal = (eye + direction * t - center) / radius;
				}
				float leave = min(next.x, min(next.y, next.z));
				if (leave >= limit)
					break;
				int3 axis = next.x == leave ? int3(1, 0, 0) : next.y == leave ? int3(0, 1, 0) :
				                                                                int3(0, 0, 1);
				cell += axis * stepCell;
				next += float3(axis) * delta;
				if (any(cell < base) || any(cell >= base + n))
					break;
			}
		}
	}

	float3 DrawProbes(float3 eye, float3 direction, float limit, float3 background)
	{
		uint found = NO_PROBE;
		float3 foundNormal = 0.0;
		FindDrawn(eye, direction, false, limit, found, foundNormal);
		FindDrawn(eye, direction, true, limit, found, foundNormal);
		float3 color = background;
		if (found != NO_PROBE) {
			if (DebugView == VIEW_PROBES)
				color = ProbeLight(found, foundNormal);
			else
				color = ProbeStateColor(found) * (0.4 + 0.6 * saturate(dot(foundNormal, -direction)));
		}
		return color;
	}

	float3 InstanceColor(uint instance)
	{
		uint h = Hash(Instances[instance].firstTriangle);
		return float3(h & 0xFF, (h >> 8) & 0xFF, (h >> 16) & 0xFF) / 255.0;
	}

	float3 DrawScene(uint2 pixel, float3 eye, float3 direction, float shown)
	{
		uint seed = Hash(pixel.y * Dimensions.x + pixel.x);
		Hit hit;
		bool found = Trace(eye, direction, FAR, false, seed, hit);
		if (DebugView == VIEW_COST)
			return Color::TurboColormap(float(hit.steps) / 200.0);
		float3 normal = found ? HitNormal(hit) : -direction;
		float shade = 0.3 + 0.7 * abs(dot(normal, direction));
		if (DebugView == VIEW_MATCH) {
			// Red is only on screen, blue only in the hierarchy
			float traced = found ? hit.range : FAR;
			float tolerance = 4.0 + 0.01 * shown;
			uint kind = traced > shown + tolerance ? 1 : (traced < shown - tolerance ? 2 : (found ? 0 : 3));
			InterlockedAdd(CountsRW[kind], 1);
			static const float3 colors[4] = { float3(0.1, 0.6, 0.1), float3(0.9, 0.05, 0.05), float3(0.1, 0.2, 1.0), float3(0.1, 0.1, 0.1) };
			return colors[kind] * shade;
		}
		if (DebugView == VIEW_INSTANCES) {
			float3 color = found ? InstanceColor(hit.instance) * shade : FarRadiance(direction);
			// What only adds light shows whatever is behind it
			return hit.effect < hit.range ? lerp(color, InstanceColor(hit.effectInstance), 0.5) : color;
		}
		if (!found)
			return FarRadiance(direction) + EffectLight(hit);
		if (DebugView == VIEW_NORMALS)
			return hit.frontFace ? normal * 0.5 + 0.5 : float3(1.0, 0.0, 1.0);
		float3 albedo = HitAlbedo(hit, normal);
		if (DebugView == VIEW_ALBEDO)
			return ColorManagement::SceneToLinear(albedo);
		return HitRadiance(hit, eye + direction * hit.range, hit.frontFace ? normal : -normal, albedo, -direction, seed) + EffectLight(hit);
	}

	// The scene as if every surface were a polished mirror
	float3 DrawReflection(uint2 pixel)
	{
		float3 position, normal;
		float3 color = 0.0;
		if (LoadSurface(pixel, position, normal))
			color = GatherReflection(position + FrameBuffer::CameraPosAdjust.xyz, normal, -normalize(position), 0.1);
		return color;
	}

	float3 Draw(uint2 pixel)
	{
		float depth = SceneDepthTexture[pixel];
		float shown = depth < 1.0 ? length(ScreenPosition(pixel, depth)) : FAR;
		float3 direction = normalize(ScreenPosition(pixel, 0.5));
		float3 eye = FrameBuffer::CameraPosAdjust.xyz;
		float3 color;
		if (DebugView == VIEW_IRRADIANCE)
			color = IrradianceTexture[pixel];
		else if (DebugView == VIEW_SCREEN_COLOR)
			color = ColorManagement::SceneToLinear(AlbedoTexture[pixel]) * (1.0 - Masks2Texture[pixel]);
		else if (DebugView == VIEW_OCCLUSION)
			color = OcclusionTexture[pixel].w;
		else if (DebugView == VIEW_REFLECTION)
			color = DrawReflection(pixel);
		else if (DebugView >= VIEW_PROBES)
			color = DrawProbes(eye, direction, shown, ColorManagement::SceneToLinear(PreExposure::Decode(MainRW[pixel].rgb)));
		else
			color = DrawScene(pixel, eye, direction, shown);
		return color;
	}
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	if (all(pixel < RTGI::Dimensions))
		MainRW[pixel] = float4(PreExposure::Encode(ColorManagement::LinearToScene(RTGI::Draw(pixel))), 1.0);
}
