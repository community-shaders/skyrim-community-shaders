#ifndef __RTGI_FORWARD_HLSLI__
#define __RTGI_FORWARD_HLSLI__

// The probes' light for the game's shaders and the deferred composite. LinearSampler must be defined
#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/Permutation.hlsli"
#define RTGI_FORWARD
#include "RTGI/FarField.hlsli"
#include "RTGI/LightVolume.hlsli"
#include "RTGI/Reflections.hlsli"

namespace RTGI
{
	// Whether this draw is part of the world. Menus, maps and the game's reflection passes are not
	bool InWorld()
	{
		uint flags = Permutation::ExtraShaderDescriptor;
		return (flags & Permutation::ExtraFlags::InWorld) && !(flags & Permutation::ExtraFlags::InReflection);
	}

	// Whether the probes know the surroundings of this draw
	bool LightsForward()
	{
		return Grids[0].Ready && InWorld();
	}

	// Whether surfaces get the directional light. In interiors where it has no shadows, it can be left to the probes
	bool HasDirectionalLight()
	{
		return !(Grids[0].BouncedSun && LightsForward());
	}

	// Whether this water leaves its reflection to UpscaleMirrorsCS
	bool DefersWaterReflection()
	{
		return Grids[0].WaterReflections && LightsForward();
	}

	// The world camera's position. FrameBuffer::CameraPosAdjust differs while the first person arms are drawn
	float3 Eye()
	{
		return GridEye;
	}

	// Reflection for draws that the probes do not light: the pattern comes from the light around the camera, the
	// brightness from the draw's own ambient light
	float3 ReflectedAmbient(float3 direction, float roughness)
	{
		float brightness = Color::RGBToLuminance(Color::Ambient(max(0.0, SharedData::GetAmbient(direction)))) * Color::ReflectionNormalisationScale;
		float3 pattern = 1.0;
		float mean = Color::RGBToLuminance(SurroundingLight(direction, 1.0));
		if (mean > 1e-5)
			pattern = SurroundingLight(direction, roughness) / mean;
		return pattern * ColorManagement::SceneToLinear(brightness.xxx);
	}

	// Specular radiance of a surface. position is relative to the camera, view points towards the camera
	float3 ReflectedLight(float3 position, float3 normal, float3 view, float roughness)
	{
		float3 light;
		[branch] if (Grids[0].Reflections && LightsForward())
			light = GatherReflection(position + Eye(), normal, view, roughness);
		else light = InWorld() ? FarAmbient(reflect(-view, normal), true) : ReflectedAmbient(reflect(-view, normal), roughness);
		return light;
	}

	// Default for MirroredLight's farLight
	float3 FarMirroredLight(float3 direction)
	{
		return HasSky() ? FilteredSky.SampleLevel(LinearSampler, direction, 0.0).rgb : FarAmbient(direction, true);
	}

	// Radiance of a mirror along the reflected direction, without the reflected sky setting. farLight is what lies past the
	// probes: the sky as far as they see it, all directions outside the grid, and everything if they give no reflections
	float3 MirroredLight(float3 position, float3 normal, float3 view, float3 direction, float3 farLight)
	{
		float3 light;
		[branch] if (Grids[0].Reflections && LightsForward())
		{
			float remaining;
			float4 seen = ReflectGrid(position + Eye(), normal, view, direction, 0.0, remaining);
			light = seen.rgb + (seen.w + remaining) * farLight;
		}
		else light = Grids[0].Reflections ? SurroundingLight(direction, 0.0) : farLight;
		return light;
	}

	// Light of a flash of the game's lightning on a surface, as far as it sees the sky. Linear, 0 at most times
	float3 FlashReaching(float3 position, float3 normal)
	{
		float3 light = 0.0;
		[branch] if (any(SharedData::FlashAmbient > 0.0))
			light = FlashLight(normal) * SkyReaching(position);
		return light;
	}

	// Mean radiance over the hemisphere, linear. position is relative to the camera
	float3 GatherForward(float3 position, float3 normal)
	{
		return GatherIrradiance(position + Eye(), normal, -normalize(position), true) + FlashReaching(position, normal);
	}

	// Share of the rain that reaches a surface, interpolated from the values stored per probe
	float RainReaching(float3 position, float3 normal)
	{
		float3 surface = position + Eye();
		GridPair grids = FindGrids(surface);
		float reaching = 1.0;
		[loop] for (uint g = 0; g < grids.count; g++)
		{
			GridCell at = CellOf(grids, g, surface, normal, -normalize(position));  // As the probes were requested
			float sum = 0.0, weightSum = 0.0;
			Knowledge cell = (Knowledge)0;
			// Lighting.hlsl compiles five times faster with this than with a loop
			[unroll] for (uint i = 0; i < 8; i++)
			{
				int3 offset = CellCorner(i), coord = at.corner + offset;
				uint probe = FindProbe(coord, at.grid), info = ProbeInfo[probe];
				float weight = cell.Add(info, CornerWeight(at.alpha, offset));
				if (weight <= 0.0)
					continue;
				// Probes behind the surface may be under a roof that the surface is part of
				float3 toProbe = float3(coord) * at.spacing - surface;
				float facing = saturate(dot(toProbe, normal) / max(length(toProbe), 1e-2)) + 0.01;
				weight *= facing * Openness(info);
				sum += weight * float((info >> PROBE_SHELTER_SHIFT) & PROBE_SHELTER) / float(PROBE_SHELTER);
				weightSum += weight;
			}
			float share = weightSum > 0.0 ? at.share * cell.ShareOnScreen() : 0.0;
			reaching += share * (sum / max(weightSum, 1e-30) - 1.0);
		}
		return saturate(reaching);
	}

	// Share of the sky around a direction that a surface's surroundings see. Places without probes count as open
	float SkyAround(float3 position, float3 normal, float3 direction)
	{
		float open = 1.0;
		[branch] if (HasSky())
		{
			float3 surface = position + Eye();
			float terms[HARMONICS];
			HarmonicTerms(direction, direction, HARMONIC_ROUGHNESS, terms);
			GridPair grids = FindGrids(surface);
			[loop] for (uint g = 0; g < grids.count; g++)
			{
				uint probes[8];
				float weights[8], missing, seen = 0.0;
				float known = WeighProbes(CellOf(grids, g, surface, normal, -normalize(position)), surface, normal, probes, weights, missing);
				[branch] if (known > 0.0)
				{
					[loop] for (uint i = 0; i < 8; i++)
					{
						[branch] if (weights[i] > 0.0)
							seen += weights[i] * ProbeOpenness(probes[i], terms);
					}
					open -= known * (1.0 - seen);
				}
			}
		}
		return saturate(open);
	}

	// Replaces the game's ambient light with the probes', in the same colour space
	float3 AmbientLight(float3 ambient, float3 position, float3 normal)
	{
		[branch] if (Grids[0].Diffuse && LightsForward())
			ambient = ColorManagement::LinearToScene(GatherForward(position, normal));
		return ambient;
	}

	// The same for effects, particles and the scattering in water, which use the light on a surface that faces up. It takes a
	// single sample of the light volume
	float3 AmbientLightFromAbove(float3 ambient, float3 position)
	{
		[branch] if (HasVolume() && LightsForward())
			ambient = ColorManagement::LinearToScene(SampleVolume(position).rgb + FlashReaching(position, float3(0.0, 0.0, 1.0)));
		return ambient;
	}

	// Replaces the ambient part that is already in a surface's colour with the probes' light
	void ReplaceAmbient(inout float3 color, inout float3 ambient, float3 albedo, float3 position, float3 normal)
	{
		[branch] if (Grids[0].Diffuse && LightsForward())
		{
			float3 light = GatherForward(position, normal) * ColorManagement::SceneToLinear(albedo);
			color = ColorManagement::SceneColor::ScaleAndAddLinear(max(0.0, color - ambient), 1.0, light);
			ambient = ColorManagement::LinearToScene(light);
		}
	}
}

#undef GridEye
#undef Spacing
#undef GridBases
#undef NormalBias
#undef ViewBias
#undef LinearClampSampler

#endif  // __RTGI_FORWARD_HLSLI__
