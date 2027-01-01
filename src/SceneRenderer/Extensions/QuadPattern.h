#pragma once

// The index list of the palette rows classes whose vertex stage pulls quads from the block (PaletteRows.h).

#include <cstdint>

namespace SceneRenderer::Api
{
	struct PaletteGeometrySource;
}

namespace SceneRenderer::Extensions
{
	inline constexpr std::uint32_t kIndexedQuads = 0x10000 / 4;

	// Any thread. Quad q's indices are 4q + {0, 1, 2, 0, 2, 3}. Made once per size and shared by the classes. False when it cannot be made.
	bool QuadPatternSource(std::uint32_t a_quads, Api::PaletteGeometrySource& a_source);
}
