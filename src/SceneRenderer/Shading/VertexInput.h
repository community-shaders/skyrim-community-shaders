#pragma once

#include <cstdint>

namespace SceneRenderer
{
	/** @brief A BSGraphics::VertexDesc's attribute flags and offsets, without the stride in bits 0-3. */
	constexpr std::uint64_t VertexLayoutOf(std::uint64_t a_vertexDesc) { return a_vertexDesc & ~0xFull; }

	/** @brief The attributes in either stream, which a pulled vertex stage can load. Bit a is attribute a. */
	constexpr std::uint32_t VertexLayoutAttributes(std::uint64_t a_layout) { return static_cast<std::uint32_t>(((a_layout >> 44) | (a_layout >> 54)) & 0x3FFu); }
}
