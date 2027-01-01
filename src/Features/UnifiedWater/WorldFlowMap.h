#pragma once

// The flow directions of the rivers of Tamriel, in one graph buffer that every water draw reads (Water.hlsl, FlowmapTexel).
//
// The buffer holds one word per cell, from the top row of cells down: 0 for a cell without flow, else the word its tile starts at. The tiles
// follow, 64x64 B8G8R8A8 texels each, and cells with the same flow share one.

#include <cstdint>
#include <string_view>

namespace WaterFlowMap
{
	inline constexpr std::string_view kId = "cs.water.flow-map";

	/** @brief The map's size in cells, and what turns a cell into its column and its row, counted from the bottom. */
	struct Grid
	{
		std::int32_t width = 0, height = 0, offsetX = 0, offsetY = 0;
		explicit operator bool() const { return width > 0; }
		bool operator==(const Grid&) const = default;
	};

	/** @brief Setup. Makes the buffer and publishes it as kId. It has no cells before Load's are adopted. */
	void Setup();

	/** @brief Main thread, once the game's data is loaded. Reads the map's file, or makes it from the game's flow textures. */
	void Load();

	/** @brief Render thread. The current buffer's grid. Without one the buffer holds nothing to read. */
	Grid Current();

	/** @brief Any thread. The next start makes the map again. */
	void RemoveFile();
}
