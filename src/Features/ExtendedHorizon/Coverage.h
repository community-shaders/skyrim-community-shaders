#pragma once

namespace HorizonWater
{
	inline constexpr int kBlockCells = 32;
	inline constexpr int kSubtileCells = 4;
	inline constexpr int kDivisions = kBlockCells / kSubtileCells;
	inline constexpr float kCellSize = 4096.0f;
	inline constexpr float kTileSize = kBlockCells * kCellSize;

	/** The three-by-three LOD32 blocks around the player, in row-major order. */
	struct Coverage
	{
		static constexpr int kWidth = 3 * kBlockCells;
		static constexpr int kSubtilesPerBlock = kDivisions * kDivisions;
		static_assert(kSubtileCells * kSubtileCells == 16);

		// Each bit is one cell in a 4x4 subtile. Only complete coverage can hide a subtile.
		bool touched[9]{};
		uint16_t cells[9][kSubtilesPerBlock]{};

		/** @brief Caches the land owner's defined cells, including unvisited master-file cells. */
		void ReadMap(RE::TESWorldSpace* world, int originX, int originY);
		/** @brief Adds this frame's live water to a copy of the map coverage. */
		void AddWater(int originX, int originY);

	private:
		void MarkCell(int x, int y);
	};
}
