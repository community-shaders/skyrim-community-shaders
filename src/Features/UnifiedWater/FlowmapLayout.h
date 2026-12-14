#pragma once
#include <cstdint>

namespace WaterFlowmapLayout
{
	constexpr std::uint32_t TexelsPerCell = 64;
	constexpr std::uint32_t MipCount = 6;
	constexpr std::uint32_t FullMipCount = 7;
	constexpr std::uint32_t MaxSourceFileBytes = 148 + 2 * TexelsPerCell * TexelsPerCell * 16;

	/** @brief Bounds a single-cell DDS before decoding or allocating its texels. */
	constexpr bool ValidSourceLayout(std::uint64_t width, std::uint64_t height, std::uint64_t depth,
		std::uint64_t arraySize, std::uint64_t mipLevels, bool useMips) noexcept
	{
		return width == TexelsPerCell && height == TexelsPerCell && depth == 1 && arraySize == 1 &&
		       mipLevels >= (useMips ? MipCount : 1) && mipLevels <= FullMipCount;
	}
	constexpr std::int32_t MaxCells = 16384 / TexelsPerCell;

	/** @brief Checks cell bounds against the 64-texel D3D11 flowmap capacity. */
	constexpr bool ValidCells(std::int32_t width, std::int32_t height) noexcept
	{
		return width > 0 && height > 0 && width <= MaxCells && height <= MaxCells;
	}

	/** @brief Accepts the full flowmap or one of its supported mip reductions. */
	constexpr bool MatchesTexture(std::uint32_t width, std::uint32_t height,
		std::int32_t cellsX, std::int32_t cellsY) noexcept
	{
		if (!ValidCells(cellsX, cellsY))
			return false;
		for (std::uint32_t mip = 0; mip < MipCount; ++mip) {
			if (width == (static_cast<std::uint32_t>(cellsX) * TexelsPerCell >> mip) &&
				height == (static_cast<std::uint32_t>(cellsY) * TexelsPerCell >> mip))
				return true;
		}
		return false;
	}
}
