#pragma once

#include <memory>
#include <unordered_map>
#include <vector>

#include "LandCell.h"
#include "TerrainVT.h"

struct LandscapeSeamsDrawn;

/**
 * @brief Picks the RVT pages to bake: LOD land layers as background, then the loaded land Drawcall Limit Fix draws from above
 * with EM_VT_BAKE variants.
 */
class TerrainVTBake
{
public:
	/// Pages up to this mip are held back while a loaded quad they cover, and the game does not hide, has no draw; coarser ones
	/// show and bake again once every such quad has one.
	static constexpr uint32_t kStrictMips = 7;
	/// Terrain quad side, world units: a cell is two quads wide.
	static constexpr double kQuadUnits = 2048.0;

	/// A loaded land quad Drawcall Limit Fix draws. The version moves with its material or its objects.
	struct GraphQuad
	{
		float x;
		float y;
		uint64_t version;
	};

	/**
	 * @brief This frame's pages. A fine page waits until every loaded quad under it that the game does not hide draws, by the quads of
	 * the last SetGraphQuads.
	 * @param contentKey Anything that changes what a page holds (blend settings); a change evicts every page.
	 */
	std::vector<TerrainVT::Page> TakeGraphPages(TerrainVT& terrainVT, const std::vector<LandCell>& a_landCells, uint64_t contentKey);

	/**
	 * @brief The loaded quads the installed land draws hold, once they moved. A quad that came or went, or whose version changed, as
	 * when a finer texture mip arrived, marks the pages over it stale.
	 */
	void SetGraphQuads(TerrainVT& terrainVT, const std::vector<GraphQuad>& a_quads);

	/** @brief The seams the land draws have. A quad whose seams came, changed or went marks the pages over it stale. An older list than the last is ignored. */
	void SetSeams(TerrainVT& terrainVT, const std::shared_ptr<const LandscapeSeamsDrawn>& a_seams);

	/** @brief Whether a drawn quad reaches into the page's tile. */
	bool GraphQuadsUnder(const TerrainVT::Page& page) const;

	/** @brief What a page of TakeGraphPages can be finished as. */
	enum class GraphBake
	{
		Complete,    // every loaded quad under it is in the bake
		Incomplete,  // some are missing, but a coarse page shows until it bakes again
		Wait,        // it stays requested
	};

	GraphBake GraphBakeOf(TerrainVT& terrainVT, const TerrainVT::Page& page) const;

	/** @brief The cells of the TES grid that are attached and have land, or that hide some of it. Game thread. */
	static std::vector<LandCell> LandCells();

private:
	using QuadVersions = std::unordered_map<uint32_t, uint64_t>;
	/** @brief Marks the pages over each quad stale that a_now and a_before do not hold at the same version. */
	static void MarkChanged(TerrainVT& terrainVT, const QuadVersions& a_before, const QuadVersions& a_now);

	/** @brief False when a loaded quad that the game does not hide lies under the page and has no draw (graphQuads). */
	bool QuadsCoverPage(const TerrainVT::Page& page) const;

	static uint32_t CellKey(int32_t x, int32_t y) { return (static_cast<uint32_t>(x) & 0xFFFF) | (static_cast<uint32_t>(y) << 16); }

	std::vector<LandCell> landCells;  // of the last TakeGraphPages
	uint64_t bakedContentKey = 0;

	QuadVersions graphQuads;
	QuadVersions seamQuads;
	uint64_t seamSerial = 0;
};
