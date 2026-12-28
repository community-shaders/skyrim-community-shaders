#ifndef __GAME_FOG_HLSLI__
#define __GAME_FOG_HLSLI__

#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"

// The game's fog for shaders to which the game does not pass its constants. Mirrors Lighting.hlsl and ISSAOComposite.hlsl
namespace GameFog
{
	// Colour of the fog between two points, and its opacity in w
	float4 Get(float range)
	{
		float amount = min(SharedData::FogMost, pow(saturate(range * SharedData::FogScale - SharedData::FogStart), SharedData::FogPower));
		return float4(lerp(ColorManagement::SRGBToWorking(SharedData::FogNearColor), ColorManagement::SRGBToWorking(SharedData::FogFarColor), amount), amount);
	}
}

#endif
