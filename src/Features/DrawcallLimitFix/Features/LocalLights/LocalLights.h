#pragma once

// Which local shadow lights draw, and which objects receive them. The caster side is in Shadows/Local.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Features::LocalLights
{
	Api::Feature Feature();

	// Objects with these flags only take lights that affect land (+0x61). kLandscape is 14, kNoLODLandFade 46 (AE 105550).
	inline constexpr std::uint64_t kLandscapeFlags = (1ull << 14) | (1ull << 46);
}
