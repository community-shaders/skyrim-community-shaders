#ifndef __RTGI_FORWARD_HLSLI__
#define __RTGI_FORWARD_HLSLI__

// The probes' light for what is lit where it is drawn. LinearSampler must be defined
#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Permutation.hlsli"
#define RTGI_FORWARD
#include "RTGI/Reflections.hlsli"
#include "RTGI/Surroundings.hlsli"

namespace RTGI
{
	// Only the world itself: menus, maps and reflections keep the game's ambient light
	bool LightsForward()
	{
		uint flags = Permutation::ExtraShaderDescriptor;
		return Grids[0].Ready && (flags & Permutation::ExtraFlags::InWorld) && !(flags & Permutation::ExtraFlags::InReflection);
	}

	// Where the world is seen from, which the cascades follow. The frame's own constant is another place while the
	// player's arms are drawn
	float3 Eye()
	{
		return CascadeOrigin[0].xyz;
	}

	// What lies around the camera, with the sky as bright as it looks. Linear
	float3 SurroundingLight(float3 direction, float roughness)
	{
		float4 around = SampleSurroundings(LinearSampler, direction, roughness);
		return ColorManagement::SceneToLinear(around.rgb) + around.w * FilteredSky.SampleLevel(LinearSampler, direction, roughness * SKY_LAST_MIP).rgb;
	}

	// What is drawn outside the world, in menus or the game's own reflections, takes the pattern of its reflection
	// from around the camera, and its brightness from the ambient light it is given
	float3 ReflectedAmbient(float3 direction, float roughness)
	{
		float brightness = Color::RGBToLuminance(Color::Ambient(max(0.0, SharedData::GetAmbient(direction)))) * Color::ReflectionNormalisationScale;
		float3 pattern = 1.0;
		float mean = Color::RGBToLuminance(SurroundingLight(direction, 1.0));
		if (mean > 1e-5)
			pattern = SurroundingLight(direction, roughness) / mean;
		return pattern * ColorManagement::SceneToLinear(brightness.xxx);
	}

	// The light a surface takes in for its reflection. The position is from the camera, view points towards it
	float3 ReflectedLight(float3 position, float3 normal, float3 view, float roughness)
	{
		float3 light;
		[branch] if (LightsForward())
			light = GatherReflection(position + Eye(), normal, view, roughness);
		else light = ReflectedAmbient(reflect(-view, normal), roughness);
		return light;
	}

	// What a mirror takes in from beyond the last cascade, where nothing better is known
	float3 FarMirroredLight(float3 direction)
	{
		return HasSky() ? FilteredSky.SampleLevel(LinearSampler, direction, 0.0).rgb : FarAmbient(direction, true);
	}

	// The light a mirror takes in, with the sky as bright as it looks. The direction is the reflected one, and the far
	// light is what the last cascade fades into
	float3 MirroredLight(float3 position, float3 normal, float3 view, float3 direction, float3 farLight)
	{
		float3 light;
		[branch] if (LightsForward())
		{
			float remaining;
			float4 seen = ReflectCascades(position + Eye(), normal, view, direction, 0.0, remaining);
			light = seen.rgb + seen.w * FilteredSky.SampleLevel(LinearSampler, direction, 0.0).rgb + remaining * farLight;
		}
		else light = SurroundingLight(direction, 0.0);
		return light;
	}

	// Mean radiance over the hemisphere of a point given from the camera, linear
	float3 GatherForward(float3 position, float3 normal)
	{
		return GatherIrradiance(position + Eye(), normal, -normalize(position));
	}

	// The probes' light in place of the game's ambient light, in the same terms
	float3 AmbientLight(float3 ambient, float3 position, float3 normal)
	{
		[branch] if (LightsForward())
			ambient = ColorManagement::LinearToScene(GatherForward(position, normal));
		return ambient;
	}

	// Takes the ambient light a surface sends back out of its colour, and adds what it sends back of the probes' light
	void ReplaceAmbient(inout float3 color, inout float3 ambient, float3 albedo, float3 position, float3 normal)
	{
		[branch] if (LightsForward())
		{
			float3 light = GatherForward(position, normal) * ColorManagement::SceneToLinear(albedo);
			color = ColorManagement::SceneColor::ScaleAndAddLinear(max(0.0, color - ambient), 1.0, light);
			ambient = ColorManagement::LinearToScene(light);
		}
	}
}

#undef CascadeOrigin
#undef CascadeBase
#undef ProbeCounts
#undef CascadeCount
#undef NormalBias
#undef ViewBias
#undef LinearClampSampler

#endif  // __RTGI_FORWARD_HLSLI__
