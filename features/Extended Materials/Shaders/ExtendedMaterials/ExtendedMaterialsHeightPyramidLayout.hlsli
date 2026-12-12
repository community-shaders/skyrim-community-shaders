#ifndef EXTENDED_MATERIALS_HEIGHT_PYRAMID_LAYOUT_HLSLI
#define EXTENDED_MATERIALS_HEIGHT_PYRAMID_LAYOUT_HLSLI

// Layout of one height pyramid slice (shared by the builder and the shader reads; mirrored by
// ExtendedMaterials::HeightPyramidCache in C++).
// Level 0 is 128x128 cells over the texture's UV square, at (0, 0). Level L >= 1 is
// (128 >> L)^2 cells stacked in the column at x = 128, from y = 128 - (256 >> L). Every
// pyramid has the same cell grid whatever its source size, so terrain layers share one grid.
// The texel at PyramidInfoTexel holds floor(log2) of the source width and height, / 255.
namespace ExtendedMaterials
{
	static const uint PyramidBaseCells = 128;
	static const uint PyramidLevels = 8;
	static const uint PyramidWidth = 192;
	static const uint PyramidHeight = 128;
	static const uint2 PyramidInfoTexel = uint2(129, 127);

	inline uint2 PyramidLevelOrigin(uint level)
	{
		return level == 0 ? uint2(0, 0) : uint2(PyramidBaseCells, PyramidBaseCells - (2 * PyramidBaseCells >> level));
	}
}

#endif  // EXTENDED_MATERIALS_HEIGHT_PYRAMID_LAYOUT_HLSLI
