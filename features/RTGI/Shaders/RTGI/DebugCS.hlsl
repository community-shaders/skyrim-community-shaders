#define BOTH_SCENES

#include "Common/ColorManagement.hlsli"
#include "RTGI/Dynamic.hlsli"
#include "RTGI/Reflections.hlsli"
#include "RTGI/Screen.hlsli"
#include "RTGI/Shading.hlsli"

Texture2D<float3> IrradianceTexture : register(t14);
Texture2D<unorm float3> AlbedoTexture : register(t15);
Texture2D<unorm float> Masks2Texture : register(t16);  // Vertex occlusion, inverted
Texture2D<unorm float4> OcclusionTexture : register(t17);
RWTexture2D<float4> MainRW : register(u0);
RWStructuredBuffer<uint> CountsRW : register(u1);  // Pixels per kind: match, only on screen, only in the BVH, sky in both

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
	static const uint VIEW_DYNAMIC = 13;
	static const uint NO_INSTANCE = 0xFFFFFFFF;
	static const float DYNAMIC_TOLERANCE = 4.0;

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

	// Finds the nearest probe sphere by stepping through the grid cells along the view ray. A probe's sphere never leaves
	// its cell: it is offset by at most 0.45 cells and has a radius of 0.05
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
		uint h = Hash(LoadInstance(instance).firstTriangle);
		return float3(h & 0xFF, (h >> 8) & 0xFF, (h >> 16) & 0xFF) / 255.0;
	}

	// Nearest hit in either BVH
	struct Seen
	{
		bool found;
		bool moving;    // A dynamic object
		Hit hit;        // Its water and effects are those of the still scene
		float3 normal;  // Facing the ray's origin
		float3 albedo;
		float3 glow;
		float3 color;  // Of its instance
	};

	// What rays can hit: the still scene with the effects, and the dynamic objects, which only reflections trace. A loop,
	// as every further copy of the traversal takes the compiler many seconds
	Seen TraceScenes(float3 origin, float3 direction, float limit, bool still, uint seed)
	{
		Seen seen = (Seen)0;
		seen.hit.range = limit;
		seen.hit.surface = seen.hit.effect = 3e38;
		[loop] for (uint scene = still ? 0 : 1; scene < 2; scene++)
		{
			Dynamic = CullBackFaces = scene == 1;
			Hit hit;
			bool found = Trace(origin, direction, seen.hit.range, false, seed, hit);
			if (found) {
				float3 normal = HitNormal(hit);
				seen.found = true;
				seen.moving = Dynamic;
				seen.normal = dot(normal, direction) > 0.0 ? -normal : normal;
				seen.albedo = HitAlbedo(hit, normal);
				seen.glow = HitGlow(hit, seen.albedo);
				seen.color = InstanceColor(hit.instance);
			}
			if (Dynamic) {
				seen.hit.steps += hit.steps;
				if (found) {
					seen.hit.range = hit.range;
					seen.hit.frontFace = true;
					seen.hit.instance = NO_INSTANCE;
				}
			} else {
				seen.hit = hit;
			}
		}
		Dynamic = CullBackFaces = false;
		return seen;
	}

	// Colour of a traced hit in the view, before the light of effects
	float3 DrawHit(Seen seen, float3 eye, float3 direction, float shown, uint seed)
	{
		Hit hit = seen.hit;
		float shade = 0.3 + 0.7 * abs(dot(seen.normal, direction));
		float3 color;
		if (DebugView == VIEW_INSTANCES)
			color = seen.color * shade;
		else if (DebugView == VIEW_NORMALS)
			color = hit.frontFace ? seen.normal * 0.5 + 0.5 : float3(1.0, 0.0, 1.0);
		else if (DebugView == VIEW_ALBEDO)
			color = ColorManagement::SceneToLinear(seen.albedo);
		else if (DebugView == VIEW_DYNAMIC)
			// Red: well in front of the drawn surface
			color = hit.range < shown - DYNAMIC_TOLERANCE ? float3(1.0, 0.0, 0.0) : ColorManagement::SceneToLinear(seen.albedo) * shade;
		else
			color = HitRadiance(hit, eye + direction * hit.range, seen.normal, seen.albedo, seen.glow, -direction, seed);
		return color;
	}

	// Red: only on screen. Blue: only in the BVHs
	float3 DrawMatch(Seen seen, float3 direction, float shown)
	{
		static const float3 colors[4] = { float3(0.1, 0.6, 0.1), float3(0.9, 0.05, 0.05), float3(0.1, 0.2, 1.0), float3(0.1, 0.1, 0.1) };
		float traced = seen.found ? seen.hit.range : FAR;
		float tolerance = 4.0 + 0.01 * shown;
		uint kind = traced > shown + tolerance ? 1 : (traced < shown - tolerance ? 2 : (seen.found ? 0 : 3));
		InterlockedAdd(CountsRW[kind], 1);
		return colors[kind] * (seen.found ? 0.3 + 0.7 * abs(dot(seen.normal, direction)) : 1.0);
	}

	float3 DrawTraced(uint2 pixel, float3 eye, float3 direction, float shown, float3 screen)
	{
		uint seed = Hash(pixel.y * Dimensions.x + pixel.x);
		bool traced = true;
		float limit = FAR;
		float3 missed = 0.0;
		if (DebugView == VIEW_DYNAMIC) {
			// Over the dimmed screen
			limit = shown + DYNAMIC_TOLERANCE;
			missed = 0.25 * screen;
		} else if (DebugView == VIEW_REFLECTION) {
			// The scene as if every surface were a polished mirror: the probes' light, and dynamic objects in front of it
			float3 position, normal;
			traced = LoadSurface(pixel, position, normal);
			if (traced) {
				missed = GatherReflection(position + eye, normal, -direction, 0.1);
				eye += position + normal * RAY_START;
				direction = reflect(direction, normal);
			}
			limit = DYNAMIC_REACH;
		} else {
			missed = FarRadiance(direction);
		}
		float3 color = missed;
		if (traced) {
			Seen seen = TraceScenes(eye, direction, limit, DebugView != VIEW_DYNAMIC, seed);
			bool shows = DebugView == VIEW_REFLECTION ? seen.moving : seen.found;
			if (DebugView == VIEW_COST)
				color = Color::TurboColormap(float(seen.hit.steps) / 200.0);
			else if (DebugView == VIEW_MATCH)
				color = DrawMatch(seen, direction, shown);
			else if (shows)
				color = DrawHit(seen, eye, direction, shown, seed);
			// Effects are blended over what is behind them, or add their light
			if (DebugView == VIEW_INSTANCES && seen.hit.effect < seen.hit.range)
				color = lerp(color, InstanceColor(seen.hit.effectInstance), 0.5);
			else if (DebugView == VIEW_ALBEDO || DebugView == VIEW_LIGHTING)
				color += EffectLight(seen.hit);
		}
		return color;
	}

	float3 Draw(uint2 pixel)
	{
		float depth = SceneDepthTexture[pixel];
		float shown = depth < 1.0 ? length(ScreenPosition(pixel, depth)) : FAR;
		float3 direction = normalize(ScreenPosition(pixel, 0.5));
		float3 eye = FrameBuffer::CameraPosAdjust.xyz;
		float3 screen = ColorManagement::SceneToLinear(PreExposure::Decode(MainRW[pixel].rgb));
		float3 color;
		if (DebugView == VIEW_IRRADIANCE)
			color = IrradianceTexture[pixel];
		else if (DebugView == VIEW_SCREEN_COLOR)
			color = ColorManagement::SceneToLinear(AlbedoTexture[pixel]) * (1.0 - Masks2Texture[pixel]);
		else if (DebugView == VIEW_OCCLUSION)
			color = OcclusionTexture[pixel].w;
		else if (DebugView == VIEW_PROBES || DebugView == VIEW_PROBE_STATES)
			color = DrawProbes(eye, direction, shown, screen);
		else
			color = DrawTraced(pixel, eye, direction, shown, screen);
		return color;
	}
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	if (all(pixel < RTGI::Dimensions))
		MainRW[pixel] = float4(PreExposure::Encode(ColorManagement::LinearToScene(RTGI::Draw(pixel))), 1.0);
}
