#pragma once

#include <cstdint>

namespace LocalShadowCandidates
{
	/**
	 * @brief The most lights a selection keeps as shadow candidates, with the sun, and as many lead Light Limit Fix's published rotation.
	 * A frame draws the maps of four at most (LightSelection::kMaxLights). The selection runs on the game's camera and the drawn one can
	 * see other lights, so it keeps more to pick from.
	 */
	inline constexpr std::uint32_t kMax = 8;
}
