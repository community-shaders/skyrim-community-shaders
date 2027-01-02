#include "TerrainVT.h"
#include "TerrainVTPasses.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>
#include <utility>

namespace
{
	constexpr uint32_t kTableEntries = TerrainVT::kTableSize * TerrainVT::kTableSize;
}

uint64_t TerrainVT::Key(uint32_t mip, int32_t x, int32_t y)
{
	return (static_cast<uint64_t>(mip) << 56) | (static_cast<uint64_t>(static_cast<uint32_t>(x) & 0xFFFFFFFu) << 28) | (static_cast<uint32_t>(y) & 0xFFFFFFFu);
}

uint32_t TerrainVT::Entry(const Page& page)
{
	return (page.tileX & 0xFFu) | ((page.tileY & 0xFFu) << 8) |
	       ((static_cast<uint32_t>(page.x >> 6) & 0x7Fu) << 16) | ((static_cast<uint32_t>(page.y >> 6) & 0x7Fu) << 23) | 0x80000000u;
}

uint32_t* TerrainVT::TableEntry(const Page& page)
{
	return &cpuTable[page.mip * kTableEntries + (static_cast<uint32_t>(page.y) & (kTableSize - 1)) * kTableSize + (static_cast<uint32_t>(page.x) & (kTableSize - 1))];
}

TerrainVT::Counters TerrainVT::CloseWindow()
{
	auto window = std::exchange(counters, {});
	window.pending = static_cast<uint32_t>(pending.size());
	for (const auto& tile : tiles) {
		window.tilesUsed += tile.used;
		window.tilesReady += tile.ready;
	}
	window.tileCount = static_cast<uint32_t>(tiles.size());
	return window;
}

void TerrainVT::DecodeRequests(const uint32_t* data)
{
	++readbackSerial;
	++counters.readbacks;
	const auto word = [&](uint32_t a_index) { return std::bit_cast<float>(data[a_index]); };
	const View seen{ { word(0), word(1), word(2) }, { word(3), word(4), word(5) }, word(6) };
	if (!SameView(view, seen)) {
		view = seen;
		viewSerial = readbackSerial;
	}
	counters.requestedPerMip = {};
	pending.clear();
	uint32_t pagesWithoutTile = 0;
	for (uint32_t mip = 0; mip < kMips; ++mip) {
		const int32_t originX = static_cast<int32_t>(data[kOriginsOffset + mip * 2]);
		const int32_t originY = static_cast<int32_t>(data[kOriginsOffset + mip * 2 + 1]);
		for (uint32_t word = 0; word < kBitmapUints; ++word) {
			uint32_t bits = data[kHeaderUints + mip * kBitmapUints + word];
			while (bits) {
				const uint32_t index = word * 32 + static_cast<uint32_t>(std::countr_zero(bits));
				bits &= bits - 1;
				const int32_t wrappedX = static_cast<int32_t>(index & (kTableSize - 1));
				const int32_t wrappedY = static_cast<int32_t>(index / kTableSize);
				Page page{ mip, originX + ((wrappedX - originX) & static_cast<int32_t>(kTableSize - 1)),
					originY + ((wrappedY - originY) & static_cast<int32_t>(kTableSize - 1)), 0, 0 };
				++counters.requestedPerMip[mip];
				const auto it = resident.find(Key(mip, page.x, page.y));
				if (it != resident.end()) {
					auto& tile = tiles[it->second];
					tile.lastRequested = readbackSerial;
					if (tile.ready) {
						// A page 64 over shares the table entry and may have taken it since.
						if (!Published(tile.page)) {
							*TableEntry(tile.page) = Entry(tile.page);
							dirtyMips |= 1u << mip;
						}
						continue;
					}
				} else {
					++pagesWithoutTile;
				}
				pending.push_back(page);
			}
		}
	}
	counters.requested = static_cast<uint32_t>(pending.size());
	counters.marked += std::accumulate(counters.requestedPerMip.begin(), counters.requestedPerMip.end(), 0u);

	// By age alone: AllocateTile keeps this view's tiles for good, and those of pages the eased bias no longer asks for don't count.
	const size_t demand = pagesWithoutTile + std::ranges::count_if(tiles, [&](const Tile& tile) { return tile.used && !Unrequested(tile); });
	if (demand > tiles.size())
		biasEase = std::min(biasEase + kBiasEaseStep, kMaxBiasEase);
	else if (demand < tiles.size() * 15 / 16)
		biasEase = std::max(biasEase - kBiasEaseStep, 0.0f);
}

void TerrainVT::Evict(uint32_t tileIndex)
{
	auto& tile = tiles[tileIndex];
	if (!tile.used)
		return;
	// Published pages include incomplete ones, which are not ready.
	if (auto* entry = TableEntry(tile.page); *entry == Entry(tile.page)) {
		++counters.entriesCleared;
		*entry = 0;
		dirtyMips |= 1u << tile.page.mip;
	}
	const auto it = resident.find(Key(tile.page.mip, tile.page.x, tile.page.y));
	if (it != resident.end() && it->second == tileIndex)
		resident.erase(it);
	tile = Tile{};
}

bool TerrainVT::SameView(const View& a_first, const View& a_second)
{
	// Compared with the view's first readback, so a slow move adds up. Mip 0's pages are 16 units wide, and a page is about a tenth of
	// its distance: within these the edge of what the view asks for moves by a small part of a page.
	constexpr float kEyeUnits = 1.0f, kTurn = 1.0f / 256.0f, kZoom = 1.0f / 256.0f;
	const auto apart = [](const float3& a, const float3& b) {
		const float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
		return x * x + y * y + z * z;
	};
	return apart(a_first.eye, a_second.eye) <= kEyeUnits * kEyeUnits && apart(a_first.forward, a_second.forward) <= kTurn * kTurn &&
	       std::abs(a_first.zoom - a_second.zoom) <= kZoom * std::abs(a_first.zoom);
}

double TerrainVT::Rank(const Page& page) const
{
	const double side = page.Side();
	const double dx = (page.x + 0.5) - view.eye.x / side;
	const double dy = (page.y + 0.5) - view.eye.y / side;
	return dx * dx + dy * dy;
}

int32_t TerrainVT::AllocateTile(const Page& page)
{
	int32_t oldest = -1, last = -1;
	double lastRank = Rank(page);
	for (uint32_t i = 0; i < tiles.size(); ++i) {
		const auto& tile = tiles[i];
		if (!tile.used)
			return static_cast<int32_t>(i);
		if (tile.lastRequested < viewSerial && Unrequested(tile) && (oldest < 0 || tile.lastRequested < tiles[oldest].lastRequested))
			oldest = static_cast<int32_t>(i);
		if (const double rank = Rank(tile.page); rank > lastRank) {
			last = static_cast<int32_t>(i);
			lastRank = rank;
		}
	}
	const int32_t taken = oldest >= 0 ? oldest : last;
	if (taken >= 0) {
		++counters.lruEvicted;
		Evict(static_cast<uint32_t>(taken));
	} else {
		++counters.allocFailed;
	}
	return taken;
}

std::vector<TerrainVT::Page> TerrainVT::TakeBakes(const std::function<bool(const Page&)>& bakeable)
{
	std::vector<Page> bakes;
	std::erase_if(pending, [&](const Page& page) {
		const auto it = resident.find(Key(page.mip, page.x, page.y));
		return it != resident.end() && tiles[it->second].ready;
	});

	// A long queue (after a load or a fast turn) drains faster, so pages catch up within a few frames.
	const size_t budget = std::min<size_t>(kBakesPerFrame + pending.size() / kBacklogPerBake, kMaxBakesPerFrame);
	std::sort(pending.begin(), pending.end(), [&](const Page& a, const Page& b) { return Rank(a) < Rank(b); });

	std::vector<Page> deferred;
	bool full = false;  // no tile can be freed for the page at hand, so for none after it. Pages with a tile still bake again into it
	size_t next = 0;
	for (; next < pending.size() && bakes.size() < budget; ++next) {
		Page page = pending[next];
		if (!bakeable(page)) {
			++counters.skipped;
			deferred.push_back(page);
			continue;
		}
		const uint64_t key = Key(page.mip, page.x, page.y);
		int32_t index;
		const auto it = resident.find(key);
		if (it != resident.end()) {
			index = static_cast<int32_t>(it->second);
		} else {
			index = full ? -1 : AllocateTile(page);
			if (index < 0) {
				full = true;
				deferred.push_back(page);
				continue;
			}
			resident[key] = static_cast<uint32_t>(index);
		}
		auto& tile = tiles[index];
		page.tileX = static_cast<uint32_t>(index) % kTilesX;
		page.tileY = static_cast<uint32_t>(index) / kTilesX;
		tile.used = true;
		tile.ready = false;
		tile.page = page;
		tile.lastRequested = readbackSerial;
		// The commit writes the page's entry into the staged slice.
		dirtyMips |= 1u << page.mip;
		bakes.push_back(page);
	}
	counters.taken += static_cast<uint32_t>(bakes.size());
	// The refused pages keep their place ahead of the ones not reached.
	pending.erase(pending.begin(), pending.begin() + next);
	pending.insert(pending.begin(), deferred.begin(), deferred.end());
	return bakes;
}

void TerrainVT::FinishPage(const Page& page, bool complete)
{
	if (page.tileX >= kTilesX || page.tileY >= kTilesY)
		return;
	auto& tile = tiles[page.tileY * kTilesX + page.tileX];
	// The tile was evicted or reassigned while the page baked.
	if (!tile.used || tile.page.mip != page.mip || tile.page.x != page.x || tile.page.y != page.y)
		return;

	tile.ready = complete;
	++(complete ? counters.finished : counters.incomplete);
	// The GPU's entry went up with the bake (TerrainPages).
	*TableEntry(page) = Entry(page);
}

bool TerrainVT::Published(const Page& page)
{
	// Tag and valid bits only: a queued page has no tile yet.
	constexpr uint32_t kTagMask = 0xFFFF0000u;
	return (*TableEntry(page) & kTagMask) == (Entry(page) & kTagMask);
}

void TerrainVT::InvalidateWorldRect(float minX, float minY, float maxX, float maxY)
{
	for (uint32_t i = 0; i < tiles.size(); ++i) {
		if (!tiles[i].used)
			continue;
		const auto rect = tiles[i].page.RectWithBorder();
		if (rect.minX < maxX && rect.maxX > minX && rect.minY < maxY && rect.maxY > minY) {
			// Stale, not evicted: the page keeps showing its old content until it rebakes into the same tile,
			// so a LOD cell or loaded cell arriving never drops its area to a coarser page or vanilla LOD.
			counters.rectEvicted += tiles[i].ready;
			tiles[i].ready = false;
		}
	}
}

void TerrainVT::InvalidateAll()
{
	for (uint32_t i = 0; i < tiles.size(); ++i) {
		counters.allEvicted += tiles[i].used;
		Evict(i);
	}
	resident.clear();
	pending.clear();
}

void TerrainVT::ResetTable(uint32_t a_tileRows)
{
	InvalidateAll();
	biasEase = 0.0f;
	tiles.assign(static_cast<size_t>(kTilesX) * a_tileRows, Tile{});
	dirtyMips = (1u << kMips) - 1;
}

void TerrainVT::UploadPageTable()
{
	for (uint32_t mip = 0; mip < kMips; ++mip) {
		if (!(dirtyMips & (1u << mip)))
			continue;
		// Each mip of the virtual texture is a slice of the table.
		writes.WriteTexture(TerrainVTPasses::Target::PageTable, 0, mip, nullptr, &cpuTable[mip * kTableEntries], kTableSize * sizeof(uint32_t));
	}
	dirtyMips = 0;
}
