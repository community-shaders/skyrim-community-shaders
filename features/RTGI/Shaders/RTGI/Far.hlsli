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

// The light from beyond the probes: what a ray brings that hits nothing, and what takes over where the probes
// know nothing. For surfaces that is the ambient light of the place; their reflections take the sky from its cube map
namespace RTGI
{
	bool HasSky()
	{
		return !(SharedData::InInterior || SharedData::HideSky);
	}

	// What a surface facing this way receives with nothing in its way: the game's ambient light, or what image based
	// lighting makes of it, with or without its light of the ground and all else around. Linear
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

	// Lifts light that is dimmer than a share of the ambient light to that. Only for what is seen: in what the
	// rays bring it would build up from bounce to bounce
	float3 AtLeast(float3 light, float3 normal, float share)
	{
		[branch] if (share > 0.0)
		{
			float3 least = share * FarAmbient(normal, true);
			light += least * saturate(1.0 - Color::RGBToLuminance(light) / max(Color::RGBToLuminance(least), 1e-9));
		}
		return light;
	}

	// What a ray brings that hits nothing: the probes trace the surroundings themselves. Light from all around a
	// surface that adds up to what it receives varies more with direction, by three halves
	float3 FarRadiance(float3 direction)
	{
		float3 facing = FarAmbient(direction, false);
		float3 mean = 0.5 * (facing + FarAmbient(-direction, false));
		return max(0.0, lerp(mean, facing, 1.5));
	}
}

#endif  // __RTGI_FAR_HLSLI__
