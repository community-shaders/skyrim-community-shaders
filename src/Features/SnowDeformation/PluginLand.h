#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

/**
 * @brief Reads the land texture layers of a worldspace's exterior cells straight from a plugin file.
 *
 * The engine keeps a cell's layers only while the cell is loaded, so the land beyond the loaded grid
 * has to be read from the LAND records. The reader pulls byte ranges through a callback and depends
 * on nothing from the game, which keeps it testable against a plugin on disk.
 */
namespace SnowPluginLand
{
	/// Texels along one side of a cell's block: one per two land vertices.
	inline constexpr uint32_t kCellTexels = 16;

	/// One exterior cell: the share of snow land textures at each texel, rows running south to north.
	struct CellSnow
	{
		int32_t x = 0;
		int32_t y = 0;
		std::array<uint8_t, kCellTexels * kCellTexels> snow{};
	};

	/// Takes a file-local form ID.
	using FormTest = std::function<bool(uint32_t)>;

	/// Fills a_out from the plugin's bytes at a_offset; false when the range runs past the end.
	using ReadAt = std::function<bool(uint64_t a_offset, std::span<uint8_t> a_out)>;

	/// @brief Master file names of a plugin, in the order the top byte of its form IDs indexes them.
	std::vector<std::string> ReadMasters(const ReadAt& a_read);

	/**
	 * @brief Appends the land of every exterior cell the plugin holds for the wanted worldspace.
	 * @param a_isWorld True for the worldspace to read.
	 * @param a_isSnow True for a land texture that carries snow.
	 * @return False when the file is not a plugin.
	 */
	bool ReadWorldLand(const ReadAt& a_read, const FormTest& a_isWorld, const FormTest& a_isSnow, std::vector<CellSnow>& a_cells);
}
