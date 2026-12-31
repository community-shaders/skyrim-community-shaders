#include "Common/ColorManagement.hlsli"
#include "RTGI/ReflectionRays.hlsli"
#include "RTGI/Reflections.hlsli"
#include "RTGI/Screen.hlsli"
#include "RTGI/Shading.hlsli"

Texture2D<float3> IrradianceTexture : register(t14);
Texture2D<unorm float3> AlbedoTexture : register(t15);
Texture2D<unorm float> Masks2Texture : register(t16);  // Vertex occlusion, inverted
RWTexture2D<float4> MainRW : register(u0);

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
	static const uint VIEW_PROBE_REFLECTIONS = 10;
	static const uint VIEW_PROBE_MIRRORS = 11;  // As VIEW_PROBE_REFLECTIONS would be if the probes held all that rays see from them
	static const uint VIEW_SCREEN_COLOR = 12;
	static const uint VIEW_OCCLUSION = 13;
	static const uint VIEW_REFLECTION = 14;
	static const uint VIEW_LOOSE = 15;  // As VIEW_LIGHTING, with characters and loose objects

	float3 ProbeLight(uint probe, float3 normal)
	{
		float3 root = ProbeIrradiance(ProbeTile(probe), normal);
		return root * root;
	}

	// What the probe alone gives a surface at the sharpest roughness it can show
	float3 ProbeReflectionColor(uint probe, float3 normal, float3 direction)
	{
		float3 reflected = reflect(direction, normal);
		float terms[HARMONICS];
		HarmonicTerms(reflected, normal, HARMONIC_ROUGHNESS, terms);
		return AddSky(ProbeReflection(probe, terms), normal, -direction, HARMONIC_ROUGHNESS);
	}

	float3 ProbeStateColor(uint probe)
	{
		uint info = ProbeInfo[probe];
		bool inside = (info & PROBE_BACKFACES) > PROBE_BACKFACES / 4;
		float3 color = any(UnpackOffset(ProbeOffset[probe], 1.0) != 0.0) ? float3(0.05, 0.25, 1.0) : float3(0.05, 1.0, 0.1);
		if (inside)
			color = float3(1.0, 0.0, 1.0);
		if (info & PROBE_INACTIVE)
			color = inside ? float3(1.0, 0.05, 0.05) : 0.35;
		if (!(info & PROBE_TRACED))
			color = float3(1.0, 0.8, 0.0);
		return color;
	}

	// Finds the nearest probe sphere of a grid by stepping through its cells along the view ray. A probe's sphere never leaves
	// its cell: it is offset by at most 0.45 cells and has a radius of 0.05
	void FindDrawn(uint grid, float3 eye, float3 direction, inout float limit, inout uint found, inout float3 foundNormal)
	{
		float3 inverse = InverseDirection(direction);
		int3 base = GridBases[grid].xyz;
		float spacing = GridSpacing(grid), radius = 0.05 * spacing;
		int3 cell = int3(floor(eye / spacing + 0.5));  // The grid contains the camera
		int3 stepCell = int3(sign(inverse));
		float3 next = ((float3(cell) + 0.5 * float3(stepCell)) * spacing - eye) * inverse;
		float3 delta = spacing * abs(inverse);
		[loop] for (int i = 0; i < 3 * GRID_SIDE; i++)
		{
			uint probe = FindProbe(cell, grid);
			float3 center = float3(cell) * spacing + UnpackOffset(ProbeOffset[probe], spacing);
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
			if (any(cell < base) || any(cell >= base + GRID_SIDE))
				break;
		}
	}

	bool FindDrawnProbe(float3 eye, float3 direction, inout float limit, out uint probe, out float3 normal)
	{
		probe = POOL;
		normal = 0.0;
		[loop] for (uint grid = 0; grid < GRIDS; grid++)
		{
			FindDrawn(grid, eye, direction, limit, probe, normal);
		}
		return probe < POOL;
	}

	float3 InstanceColor(uint instance)
	{
		uint h = Hash(Instances[instance].firstTriangle);
		return Bytes(h).rgb / 255.0;
	}

	// What a ray hits
	struct Seen
	{
		bool found;
		Hit hit;
		float3 normal;  // Facing the ray's origin
		float3 albedo;
	};

	Seen TraceScene(float3 origin, float3 direction, uint seed)
	{
		Seen seen = (Seen)0;
		SceneRoot = DebugView == VIEW_LOOSE ? WHOLE_ROOT : SCENE_ROOT;
		seen.found = Trace(origin, direction, FAR, false, seed, seen.hit);
		SceneRoot = SCENE_ROOT;
		[branch] if (seen.found)
		{
			float3 normal = HitNormal(seen.hit);
			seen.normal = seen.hit.frontFace ? normal : -normal;
			seen.albedo = HitAlbedo(seen.hit, normal);
		}
		return seen;
	}

	// Light that arrives around a hit, from the probes nearby. Away from the screen there are none
	float3 AroundHit(LitHit lit, float3 view)
	{
		float3 directions[GATHER_DIRECTIONS];
		[unroll] for (uint d = 0; d < GATHER_DIRECTIONS; d++)
			directions[d] = lit.normal;
		Gathered gathered = GatherKnown(lit.position, lit.normal, view, directions, false);
		return gathered.light[0] + (1.0 - gathered.known) * FarAmbient(lit.normal, false);
	}

	// Colour of a traced hit in the view, before the light of effects
	float3 DrawHit(Seen seen, float3 eye, float3 direction, uint seed)
	{
		Hit hit = seen.hit;
		float shade = 0.3 + 0.7 * abs(dot(seen.normal, direction));
		float3 color;
		if (DebugView == VIEW_INSTANCES)
			color = InstanceColor(hit.instance) * shade;
		else if (DebugView == VIEW_NORMALS)
			color = hit.frontFace ? seen.normal * 0.5 + 0.5 : float3(1.0, 0.0, 1.0);
		else if (DebugView == VIEW_ALBEDO)
			color = ColorManagement::SceneToLinear(seen.albedo);
		else {
			LitHit lit = LightHit(hit, eye + direction * hit.range, seen.normal, seen.albedo, HitGlow(hit, seen.albedo), -direction, RoomOf(hit.instance), seed);
			color = Fogged(lit.light + lit.reflected * AroundHit(lit, -direction), eye, direction, hit.range);
		}
		return color;
	}

	// Red: only on screen. Blue: only in the BVH
	float3 DrawMatch(Seen seen, float3 direction, float shown)
	{
		static const float3 colors[4] = { float3(0.1, 0.6, 0.1), float3(0.9, 0.05, 0.05), float3(0.1, 0.2, 1.0), float3(0.1, 0.1, 0.1) };
		float traced = seen.found ? seen.hit.range : FAR;
		float tolerance = 4.0 + 0.01 * shown;
		uint kind = traced > shown + tolerance ? 1 : (traced < shown - tolerance ? 2 : (seen.found ? 0 : 3));
		return colors[kind] * (seen.found ? 0.3 + 0.7 * abs(dot(seen.normal, direction)) : 1.0);
	}

	// The scene as if every surface were as smooth as the harmonics of the probes can show
	float3 DrawReflection(uint2 pixel, float3 eye)
	{
		float3 position, normal, color = 0.0;
		[branch] if (LoadSurface(pixel, position, normal))
			color = Reflections ? GatherReflection(position + eye, normal, -normalize(position), HARMONIC_ROUGHNESS) : FarAmbient(reflect(normalize(position), normal), true);
		return color;
	}

	float3 DrawTraced(uint2 pixel, float3 eye, float3 direction, float shown)
	{
		uint seed = Hash(pixel.y * Dimensions.x + pixel.x);
		Seen seen = TraceScene(eye, direction, seed);
		float3 color;
		if (DebugView == VIEW_COST)
			color = Color::TurboColormap(float(seen.hit.steps) / 200.0);
		else if (DebugView == VIEW_MATCH)
			color = DrawMatch(seen, direction, shown);
		else if (seen.found)
			color = DrawHit(seen, eye, direction, seed);
		else
			color = FarRadiance(direction);
		// Effects are blended over what is behind them, or add their light
		if (DebugView == VIEW_INSTANCES && seen.hit.effect < seen.hit.range)
			color = lerp(color, InstanceColor(seen.hit.effectInstance), 0.5);
		else if (DebugView == VIEW_ALBEDO || DebugView == VIEW_LIGHTING || DebugView == VIEW_LOOSE || DebugView == VIEW_PROBE_MIRRORS)
			color += EffectLight(seen.hit);
		return color;
	}

	float3 Draw(uint2 pixel)
	{
		float depth = SceneDepthTexture[pixel];
		float shown = depth < 1.0 ? length(ScreenPosition(pixel, depth)) : FAR;
		float3 direction = normalize(ScreenPosition(pixel, 0.5));
		float3 eye = FrameBuffer::CameraPosAdjust.xyz;
		float3 screen = ColorManagement::SceneToLinear(PreExposure::Decode(MainRW[pixel].rgb));
		float3 color = screen;
		bool traced = false;
		if (DebugView == VIEW_IRRADIANCE)
			color = IrradianceTexture[pixel];
		else if (DebugView == VIEW_SCREEN_COLOR)
			// Only that of skin lacks the vertex occlusion, see DeferredCompositeCS.hlsl
			color = ColorManagement::SceneToLinear(AlbedoTexture[pixel] * (MasksTexture[pixel].x > 0.0 ? 1.0 - Masks2Texture[pixel] : 1.0)) * (1.0 - LightFromBehind(pixel));
		else if (DebugView == VIEW_OCCLUSION)
			color = OcclusionTexture[pixel].w;
		else if (DebugView == VIEW_PROBES || DebugView == VIEW_PROBE_STATES || DebugView == VIEW_PROBE_REFLECTIONS || DebugView == VIEW_PROBE_MIRRORS) {
			uint probe;
			float3 normal;
			[branch] if (FindDrawnProbe(eye, direction, shown, probe, normal))
			{
				if (DebugView == VIEW_PROBES)
					color = ProbeLight(probe, normal);
				else if (DebugView == VIEW_PROBE_STATES)
					color = ProbeStateColor(probe) * (0.4 + 0.6 * saturate(dot(normal, -direction)));
				else if (DebugView == VIEW_PROBE_REFLECTIONS)
					color = ProbeReflectionColor(probe, normal, direction);
				else {
					eye += direction * shown;
					direction = reflect(direction, normal);
					traced = true;
				}
			}
		} else if (DebugView == VIEW_REFLECTION)
			color = DrawReflection(pixel, eye);
		else
			traced = true;
		[branch] if (traced)
			color = DrawTraced(pixel, eye, direction, shown);
		return color;
	}
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	if (all(pixel < RTGI::Dimensions))
		MainRW[pixel] = float4(PreExposure::Encode(ColorManagement::LinearToScene(RTGI::Draw(pixel))), 1.0);
}
