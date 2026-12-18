#pragma once

// Light Limit Fix: while loaded, a Lighting draw reads its clustered lights (t35-t37) and StrictLightData (PS b3),
// whose only per-object value in the main pass is the room index. The integration registers what DCLF needs to draw both:
// a "light limit fix" classify input, the room index as an ancestor value, the light buffers as graph buffers,
// and the local shadow cache (t102, t103) as frame textures for its graph path.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Integrations::LightLimitFix
{
	// t35-t37: its lights, light index list and light grid, as graph buffers at consecutive registers.
	inline constexpr std::uint32_t kLightsRegister = 35;
	inline constexpr std::uint32_t kGraphBuffers = 3;
	// t102 and t103: the local shadow cache's slot data and shadow maps, as frame textures.
	inline constexpr std::uint32_t kLocalShadowDataRegister = 102;
	inline constexpr std::uint32_t kLocalShadowMapsRegister = 103;
	// The room index in the object record's first word, -1 outside rooms.
	inline constexpr std::uint32_t kRoomRecordWord = 0;
	inline constexpr std::int32_t kNoRoom = -1;

	Api::Feature Integration();
}
