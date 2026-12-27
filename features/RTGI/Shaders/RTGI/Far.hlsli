#ifndef __RTGI_FAR_HLSLI__
#define __RTGI_FAR_HLSLI__

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"

#if defined(IBL)
#	if !defined(RTGI_FORWARD)
#		define IBL_PROBES
#	endif
#	include "IBL/IBL.hlsli"
#endif

// Fallback light: for rays that miss, and where no probe has light. Surfaces use the game's ambient light, reflections
// the sky's cube map
namespace RTGI
{
	bool HasSky()
	{
		return !(SharedData::InInterior || SharedData::HideSky);
	}

	// Unoccluded ambient light for a normal, linear: the game's, or the image based lighting's if enabled. surroundings
	// adds its environment term to the sky's
	float3 FarAmbient(float3 normal, bool surroundings)
	{
		float3 ambient = Color::Ambient(max(0.0, SharedData::GetAmbient(normal)));
#if defined(IBL)
		if (SharedData::iblSettings.EnableIBL && HasSky()) {
			ImageBasedLighting::DiffuseIBLTerms terms = ImageBasedLighting::GetDiffuseIBLTerms(ambient, -normal);
			ambient = terms.sky + (surroundings || SharedData::iblSettings.DALCMode >= 2 ? terms.env : 0.0);
		}
#endif
		return ColorManagement::SceneToLinear(max(0.0, ambient));
	}

	// Adds a share of the ambient light, which the game gives every surface no matter what surrounds it. Light on its way to
	// a probe must leave out the surroundings, as they are made from the probes and the light would grow with every bounce
	float3 AddAmbient(float3 light, float3 normal, float share, bool surroundings = true)
	{
		[branch] if (share > 0.0)
			light += share * FarAmbient(normal, surroundings);
		return light;
	}

	// Radiance of a ray that misses. The ambient light is an irradiance; the first order radiance that integrates to it
	// varies 3/2 times as much with direction
	float3 FarRadiance(float3 direction)
	{
		float3 facing = FarAmbient(direction, false);
		float3 mean = 0.5 * (facing + FarAmbient(-direction, false));
		return max(0.0, lerp(mean, facing, 1.5));
	}
}

#endif  // __RTGI_FAR_HLSLI__
