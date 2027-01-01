#pragma once

#include <DirectXTex.h>

namespace Util
{
	/** @brief Lowercase, backslashed path relative to Data, as BSResourceNiBinaryStream expects. */
	std::string ResourcePath(std::string_view path);

	/** @brief Reads a loose or archived .dds; false when missing or invalid. */
	bool LoadDDS(const std::string& resourcePath, DirectX::ScratchImage& image);

	/** @brief Returns the largest mip within maxSize, else the smallest one. */
	const DirectX::Image& FindMip(const DirectX::ScratchImage& image, size_t maxSize);
}
