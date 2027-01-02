#ifndef EXTENDED_MATERIALS_HEIGHT_PYRAMID_LAYOUT_HLSLI
#define EXTENDED_MATERIALS_HEIGHT_PYRAMID_LAYOUT_HLSLI

// How one height texture's pyramid lies in its buffer, shared by the shader that builds it (HeightPyramid.cs.hlsl) and the ones
// that read it (ExtendedMaterialsHeightPyramid.hlsli). C++: src/EnginePorts/Textures/HeightBounds.cpp.
//
// Two bytes per cell, the smallest height then the largest, so two cells per uint. The levels follow each other, finest first,
// each row by row.

namespace ExtendedMaterials
{
	/// Level 0 is 128x128 cells over the texture's UV square, and each further level halves that.
	static const uint PyramidBaseCells = 128;
	static const uint PyramidLevels = 8;
	/// The cells of all levels.
	static const uint PyramidCells = 21845;

	/// Index of a level's first cell: the sum of 4^(7 - k) over the finer levels k. 0x5555 has a bit for each power of four.
	inline uint PyramidLevelFirstCell(uint level)
	{
		return 0x5555u & (0xFFFF0000u >> (2u * level));
	}

	/// Index of a cell of a level. A level has 128 >> level cells a side.
	inline uint PyramidCellIndex(uint level, uint2 cell)
	{
		return PyramidLevelFirstCell(level) + cell.y * (PyramidBaseCells >> level) + cell.x;
	}
}

#endif  // EXTENDED_MATERIALS_HEIGHT_PYRAMID_LAYOUT_HLSLI
