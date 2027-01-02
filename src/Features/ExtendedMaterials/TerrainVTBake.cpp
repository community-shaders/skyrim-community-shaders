#include "TerrainVTBake.h"

#include "EngineFixes/LandscapeSeamsFix.h"

#include <algorithm>
#include <cmath>

std::vector<LandCell> TerrainVTBake::LandCells()
{
	std::vector<LandCell> cells;
	Util::ForEachGridCell([&](RE::TESObjectCELL& cell, int32_t x, int32_t y) {
		// From the cell, not the plugin files: a child worldspace that shares its parent's land still hides quads of its own.
		const auto* exterior = cell.GetCoordinates();
		const LandCell land{ .x = x,
			.y = y,
			.hiddenQuads = static_cast<std::uint8_t>(exterior ? exterior->landHideFlags.underlying() & 0xF : 0),
			.loaded = cell.IsAttached() && cell.GetRuntimeData().cellLand };
		if (land.loaded || land.hiddenQuads)
			cells.push_back(land);
	});
	return cells;
}

bool TerrainVTBake::QuadsCoverPage(const TerrainVT::Page& page) const
{
	// The border too: filter taps at the page edge read it, and the bake draws into it.
	const auto rect = page.RectWithBorder();
	for (const auto& cell : landCells) {
		if (!cell.loaded)
			continue;
		for (int32_t q = 0; q < 4; ++q) {
			// Hidden land never draws, so nothing would end the wait for it.
			if ((cell.hiddenQuads >> q) & 1)
				continue;
			const int32_t qx = cell.x * 2 + (q & 1), qy = cell.y * 2 + (q >> 1);
			const double minX = qx * kQuadUnits, minY = qy * kQuadUnits;
			if (minX < rect.maxX && minX + kQuadUnits > rect.minX && minY < rect.maxY && minY + kQuadUnits > rect.minY && !graphQuads.contains(CellKey(qx, qy)))
				return false;
		}
	}
	return true;
}

std::vector<TerrainVT::Page> TerrainVTBake::TakeGraphPages(TerrainVT& terrainVT, const std::vector<LandCell>& a_landCells,
	uint64_t contentKey)
{
	landCells = a_landCells;
	if (contentKey != bakedContentKey) {
		bakedContentKey = contentKey;
		terrainVT.InvalidateAll();
	}
	return terrainVT.TakeBakes([&](const TerrainVT::Page& page) { return GraphBakeOf(terrainVT, page) != GraphBake::Wait; });
}

void TerrainVTBake::MarkChanged(TerrainVT& terrainVT, const QuadVersions& a_before, const QuadVersions& a_now)
{
	const auto stale = [&](uint32_t a_key) {
		const float x = static_cast<int16_t>(a_key & 0xFFFF), y = static_cast<int16_t>(a_key >> 16);
		constexpr auto kSide = static_cast<float>(kQuadUnits);
		terrainVT.InvalidateWorldRect(x * kSide, y * kSide, (x + 1) * kSide, (y + 1) * kSide);
	};
	for (const auto& [key, version] : a_now)
		if (const auto last = a_before.find(key); last == a_before.end() || last->second != version)
			stale(key);
	for (const auto& [key, version] : a_before)
		if (!a_now.contains(key))
			stale(key);
}

void TerrainVTBake::SetSeams(TerrainVT& terrainVT, const std::shared_ptr<const LandscapeSeamsDrawn>& a_seams)
{
	if (!a_seams || a_seams->serial <= seamSerial)
		return;
	seamSerial = a_seams->serial;
	QuadVersions current;
	for (const auto& quad : a_seams->quads)
		current[CellKey(quad.x, quad.y)] += quad.version;
	MarkChanged(terrainVT, seamQuads, current);
	seamQuads = std::move(current);
}

void TerrainVTBake::SetGraphQuads(TerrainVT& terrainVT, const std::vector<GraphQuad>& a_quads)
{
	QuadVersions current;
	for (const auto& quad : a_quads) {
		const auto x = static_cast<int32_t>(std::floor(quad.x / kQuadUnits));
		const auto y = static_cast<int32_t>(std::floor(quad.y / kQuadUnits));
		current[CellKey(x, y)] += quad.version;
	}
	MarkChanged(terrainVT, graphQuads, current);
	graphQuads = std::move(current);
}

bool TerrainVTBake::GraphQuadsUnder(const TerrainVT::Page& page) const
{
	const auto rect = page.RectWithBorder();
	for (auto y = static_cast<int32_t>(std::floor(rect.minY / kQuadUnits)); y * kQuadUnits < rect.maxY; ++y)
		for (auto x = static_cast<int32_t>(std::floor(rect.minX / kQuadUnits)); x * kQuadUnits < rect.maxX; ++x)
			if (graphQuads.contains(CellKey(x, y)))
				return true;
	return false;
}

TerrainVTBake::GraphBake TerrainVTBake::GraphBakeOf(TerrainVT& terrainVT, const TerrainVT::Page& page) const
{
	if (QuadsCoverPage(page))
		return GraphBake::Complete;
	return page.mip > kStrictMips && !terrainVT.Published(page) ? GraphBake::Incomplete : GraphBake::Wait;
}
