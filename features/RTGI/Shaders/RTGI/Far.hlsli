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
	// Unoccluded ambient light for a normal, linear: the game's, or the image based lighting's if enabled. surroundings
	// adds its environment term to the sky's. Light on its way to a probe must leave it out if it is made from the probes, as
	// the light would grow with every bounce. From DALC mode 2 on, that term is the game's ambient light
	float3 FarAmbient(float3 normal, bool surroundings)
	{
		float3 ambient = Color::Ambient(max(0.0, SharedData::GetAmbient(normal) - SharedData::GetFlash(normal)));
#if defined(IBL)
		if (SharedData::iblSettings.EnableIBL && HasSky()) {
			ImageBasedLighting::DiffuseIBLTerms terms = ImageBasedLighting::GetDiffuseIBLTerms(ambient, -normal);
			ambient = terms.sky + (surroundings || SharedData::iblSettings.DALCMode >= 2 ? terms.env : 0.0);
		}
#endif
		return ColorManagement::SceneToLinear(max(0.0, ambient));
	}

	// What a flash of the game's lightning adds to the game's ambient light, linear. FarAmbient leaves it out, as the probes
	// would hold on to it. Surfaces get it directly, see FlashReaching
	float3 FlashLight(float3 normal)
	{
		float3 ambient = SharedData::GetAmbient(normal);
		float3 before = Color::Ambient(max(0.0, ambient - SharedData::GetFlash(normal)));
		ambient = Color::Ambient(max(0.0, ambient));
#if defined(IBL)
		// Image based lighting weights the game's ambient light, as presets do at night. Without the probes, it is also what
		// the environment term of the first two modes is made from
		if (SharedData::iblSettings.EnableIBL && HasSky()) {
			float3 sky = ImageBasedLighting::GetDiffuseIBLTerms(0.0, -normal).sky;
			float weight = SharedData::iblSettings.DALCMode >= 2 ? SharedData::iblSettings.DALCAmount : SharedData::iblSettings.EnvIBLScale;
			ambient = ambient * weight + sky;
			before = before * weight + sky;
		}
#endif
		return max(0.0, ColorManagement::SceneToLinear(ambient) - ColorManagement::SceneToLinear(before));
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
