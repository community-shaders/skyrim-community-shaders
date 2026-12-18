#pragma once

// The index list of palette rows classes whose vertex stage pulls quads from the block (PaletteRows.h).

#include <cstdint>

namespace SceneRenderer::Api
{
	struct PaletteGeometrySource;
}

namespace SceneRenderer::Extensions
{
	/** @brief The most quads of four vertices that 16-bit indices name. */
	inline constexpr std::uint32_t kIndexedQuads = 0x10000 / 4;

	/**
	 * @brief Fills a_source with a pattern of a_quads quads: quad q's indices 4q + {0, 1, 2, 0, 2, 3}, and a vertex buffer the stages never
	 * read. Made once for each size and shared by the classes. False when it cannot be made. Any thread.
	 */
	bool QuadPatternSource(std::uint32_t a_quads, Api::PaletteGeometrySource& a_source);
}
