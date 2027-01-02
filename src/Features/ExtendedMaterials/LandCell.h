#pragma once

#include <cstdint>

/** @brief A cell of the TES grid, as the snapshot capture found it. */
struct LandCell
{
	std::int32_t x = 0, y = 0;     // absolute cell
	std::uint8_t hiddenQuads = 0;  // landHideFlags: bit y * 2 + x of a quad is set where the game hides its land
	bool loaded = false;           // attached and with land

	bool operator==(const LandCell&) const = default;
};
