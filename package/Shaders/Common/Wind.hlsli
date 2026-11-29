#ifndef __WIND_DEPENDENCY_HLSL__
#define __WIND_DEPENDENCY_HLSL__

#include "Common/SharedData.hlsli"

// Shared wind, read from SharedData. Same for every feature, so grass, trees, particles and clouds agree.
// Direction is (cos a, sin a) with a = Sky::windAngle (counter-clockwise from +X): the way rain and snow move.
namespace Wind
{
	struct Ambient
	{
		float2 direction;  // unit vector
		float angle;       // radians
		float speed;       // 0-1
		float storminess;  // 0 calm to 1 storm
	};

	Ambient GetAmbient()
	{
		Ambient ambient;
		ambient.direction = SharedData::WindAmbient.xy;
		ambient.speed = SharedData::WindAmbient.z;
		ambient.storminess = SharedData::WindAmbient.w;
		ambient.angle = SharedData::WindReserved.x;
		return ambient;
	}
}

#endif  // __WIND_DEPENDENCY_HLSL__
