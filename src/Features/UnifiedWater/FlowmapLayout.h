#pragma once
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

namespace WaterFlowmapLayout
{
	constexpr std::uint32_t TexelsPerCell = 64;
	constexpr std::uint32_t FullMipCount = 7;
	constexpr std::uint32_t MaxTexels = 16384;  // a D3D11 texture's largest side
	constexpr std::uint32_t MaxSourceFileBytes = 148 + 2 * TexelsPerCell * TexelsPerCell * 16;

	/** @brief Bounds a single-cell DDS before decoding or allocating its texels. */
	constexpr bool ValidSourceLayout(std::uint64_t width, std::uint64_t height, std::uint64_t depth,
		std::uint64_t arraySize, std::uint64_t mipLevels) noexcept
	{
		return width == TexelsPerCell && height == TexelsPerCell && depth == 1 && arraySize == 1 &&
		       mipLevels >= 1 && mipLevels <= FullMipCount;
	}
	constexpr std::int32_t MaxCells = MaxTexels / TexelsPerCell;

	/** @brief Checks cell bounds against the 64-texel D3D11 flowmap capacity. */
	constexpr bool ValidCells(std::int32_t width, std::int32_t height) noexcept
	{
		return width > 0 && height > 0 && width <= MaxCells && height <= MaxCells;
	}

	/** @brief Cell size and origin encoded in a generated flowmap's file name. */
	struct Layout
	{
		std::int32_t width, height, offsetX, offsetY;
	};

	namespace detail
	{
		constexpr bool IEqualsAscii(std::string_view a, std::string_view b) noexcept
		{
			if (a.size() != b.size())
				return false;
			for (std::size_t i = 0; i < a.size(); ++i) {
				const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
				if (lower(a[i]) != lower(b[i]))
					return false;
			}
			return true;
		}
	}

	/**
	 * @brief Parses a generated atlas name, Tamriel-Flowcells.W.H.X.Y[.GENERATION].dds, ignoring the case of prefix and extension.
	 * @param name File name without directories.
	 * @param maxOffset Largest cell offset a generated atlas can have on either axis.
	 * @return The layout, or nullopt for any other name, including the bare prefix and out-of-range fields.
	 */
	inline std::optional<Layout> ParseFilename(std::string_view name, std::int32_t maxOffset)
	{
		constexpr std::string_view prefix = "Tamriel-Flowcells.";
		constexpr std::string_view suffix = ".dds";
		// A name like "Tamriel-Flowcells.dds" shares its dot between prefix and suffix; reject it before slicing.
		if (name.size() <= prefix.size() + suffix.size() || !detail::IEqualsAscii(name.substr(0, prefix.size()), prefix) ||
			!detail::IEqualsAscii(name.substr(name.size() - suffix.size()), suffix))
			return std::nullopt;

		const char* cursor = name.data() + prefix.size();
		const char* end = name.data() + name.size() - suffix.size();
		Layout layout{};
		for (auto* field : { &layout.width, &layout.height, &layout.offsetX, &layout.offsetY }) {
			if (field != &layout.width && (cursor == end || *cursor++ != '.'))
				return std::nullopt;
			const auto [next, error] = std::from_chars(cursor, end, *field);
			if (error != std::errc{})
				return std::nullopt;
			cursor = next;
		}
		// Generated names end in a 16-digit hex generation; names from before it carry none.
		if (cursor != end) {
			if (*cursor++ != '.' || end - cursor != 16)
				return std::nullopt;
			std::uint64_t generation{};
			const auto [next, error] = std::from_chars(cursor, end, generation, 16);
			if (error != std::errc{} || next != end)
				return std::nullopt;
		}
		if (!ValidCells(layout.width, layout.height) ||
			layout.offsetX < -maxOffset || layout.offsetX > maxOffset ||
			layout.offsetY < -maxOffset || layout.offsetY > maxOffset)
			return std::nullopt;
		return layout;
	}

	/**
	 * @brief Where a packed flowmap keeps its cells. Most cells of a world have no flow, so only the different tiles are stored.
	 * The texture's first row starts with the signature. The rows after it are the index: one texel per cell, from the top row of
	 * cells down, with the tile's column in R, its row in G, and A set when the cell has a tile. The tiles start at the
	 * next multiple of TexelsPerCell. Water.hlsl reads this layout (FlowmapTexel).
	 */
	struct Packing
	{
		std::uint32_t columns = 0;    // tiles in a row
		std::uint32_t firstTile = 0;  // the texel row the tiles start at
		std::uint32_t width = 0, height = 0;
	};

	constexpr std::uint32_t MaxTilesPerAxis = 255;                              // what an index texel can name
	constexpr std::array<std::uint8_t, 4> Signature{ 0x46, 0x4C, 0x4F, 0x57 };  // B, G, R, A

	/** @brief The packing of a_tiles tiles for a map of a_cellsX by a_cellsY cells, or nullopt when a texture can't hold them. */
	constexpr std::optional<Packing> Pack(std::uint32_t a_tiles, std::int32_t a_cellsX, std::int32_t a_cellsY) noexcept
	{
		if (!a_tiles || !ValidCells(a_cellsX, a_cellsY))
			return std::nullopt;
		const auto upTo = [](std::uint32_t a_texels) { return (a_texels + TexelsPerCell - 1) / TexelsPerCell; };
		Packing packing;
		packing.columns = upTo(static_cast<std::uint32_t>(a_cellsX));
		while (packing.columns * packing.columns < a_tiles)
			++packing.columns;
		const std::uint32_t rows = (a_tiles + packing.columns - 1) / packing.columns;
		if (packing.columns > MaxTilesPerAxis || rows > MaxTilesPerAxis)
			return std::nullopt;
		packing.firstTile = upTo(static_cast<std::uint32_t>(a_cellsY) + 1) * TexelsPerCell;
		packing.width = packing.columns * TexelsPerCell;
		packing.height = packing.firstTile + rows * TexelsPerCell;
		if (packing.width > MaxTexels || packing.height > MaxTexels)
			return std::nullopt;
		return packing;
	}

	/** @brief Whether a texture of this size can be the packed flowmap of a map of a_cellsX by a_cellsY cells. */
	constexpr bool MatchesTexture(std::uint64_t a_width, std::uint64_t a_height, std::int32_t a_cellsX, std::int32_t a_cellsY) noexcept
	{
		const auto least = Pack(1, a_cellsX, a_cellsY);
		return least && a_width <= MaxTexels && a_height <= MaxTexels && a_width % TexelsPerCell == 0 && a_height % TexelsPerCell == 0 &&
		       a_width >= least->width && a_height >= least->height;
	}
}
