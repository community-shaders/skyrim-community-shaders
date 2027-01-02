#pragma once

#include <array>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

#include "TerrainVTPasses.h"

/**
 * @brief Landscape runtime virtual texture (sampling: ExtendedMaterialsTerrainVT.hlsli): a toroidal page table
 * over a tile pool (BC7, height BC4), filled from depth feedback under an LRU. This is the residency; TerrainVTPasses holds the GPU side.
 */
class TerrainVT
{
public:
	static constexpr uint32_t kMips = 12;  // EM_VT_MIPS
	static constexpr uint32_t kPageTexels = 128;
	static constexpr uint32_t kBorder = 8;                              // EM_VT_BORDER: absorbs an 8x anisotropic footprint (EM_VT_MAX_ANISO)
	static constexpr uint32_t kTileTexels = kPageTexels + 2 * kBorder;  // 144
	static constexpr uint32_t kTilesX = 64;                             // EM_VT_TILES
	/// The most rows the pool has (TerrainVTPasses::TileRows). A 1440p view of open terrain requests about 3000 pages.
	static constexpr uint32_t kTilesY = 64;
	static constexpr uint32_t kTableSize = 64;
	static constexpr uint32_t kSlices = 4;  // albedo, normal + gloss, RMAOS, height
	/// Mip 0 texel, world units.
	static constexpr double kTexel0 = 0.125;
	/// Bakes per frame: kBakesPerFrame, plus one per kBacklogPerBake pages still queued, up to kMaxBakesPerFrame.
	static constexpr uint32_t kBakesPerFrame = 16;
	static constexpr uint32_t kBacklogPerBake = 16;
	static constexpr uint32_t kMaxBakesPerFrame = 24;
	/// Readbacks a tile must go unrequested before it can be evicted. The 1/8-res feedback flickers
	/// between neighbouring pages, so a shorter age evicts pages still on screen.
	static constexpr uint32_t kEvictAge = 16;
	/// Mips the bias eases per readback. Demand stays high for kEvictAge readbacks after a turn, which moves the bias by only 1/16.
	static constexpr float kBiasEaseStep = 1.0f / 256.0f;
	/// Covers the strongest bias, about -2.6 with DLSS Ultra Performance.
	static constexpr float kMaxBiasEase = 3.0f;

	/// Request buffer layout in uints: the view, kMips x 128 bitmap words, kMips x int2 window origins.
	static constexpr uint32_t kHeaderUints = 8;
	static constexpr uint32_t kBitmapUints = kTableSize * kTableSize / 32;
	static constexpr uint32_t kOriginsOffset = kHeaderUints + kMips * kBitmapUints;
	static constexpr uint32_t kRequestUints = kOriginsOffset + kMips * 2;

	/// A world xy rectangle in absolute world units.
	struct WorldRect
	{
		double minX;
		double minY;
		double maxX;
		double maxY;
	};

	/// A virtual page and the pool tile it bakes into.
	struct Page
	{
		uint32_t mip;
		int32_t x;
		int32_t y;
		uint32_t tileX;
		uint32_t tileY;

		/** @brief Page side in world units. */
		double Side() const { return static_cast<double>(kPageTexels) * kTexel0 * static_cast<double>(1u << mip); }
		/** @brief Texel size in world units. */
		double Texel() const { return kTexel0 * static_cast<double>(1u << mip); }
		/** @brief World rectangle of the page without its border. */
		WorldRect Rect() const
		{
			const double side = Side();
			return { x * side, y * side, (x + 1) * side, (y + 1) * side };
		}
		/** @brief World rectangle of the page including the kBorder texel border: the area its tile covers. */
		WorldRect RectWithBorder() const
		{
			const double side = Side(), border = kBorder * Texel();
			return { x * side - border, y * side - border, (x + 1) * side + border, (y + 1) * side + border };
		}
	};

	/** @brief For TerrainPages' lane, which has it to itself. The page table's changes go to a_writes. It has no tiles before ResetTable. */
	explicit TerrainVT(TerrainVTPasses::Writes& a_writes) :
		writes(a_writes) {}

	/**
	 * @brief Pages to bake this frame, best Rank first, within the frame's bake budget. Their tiles are reserved. A page `bakeable`
	 * refuses stays requested without taking budget or a tile, and returns on a later frame. So does one that no tile can be freed for.
	 */
	std::vector<Page> TakeBakes(const std::function<bool(const Page&)>& bakeable);

	/**
	 * @brief Notes a baked page as published: the run that baked it encoded its tile and uploaded its page-table entry (TerrainVTPasses).
	 * @param complete False when loaded land over the page was missing from the bake: the page shows, and
	 * bakes again while it is requested.
	 */
	void FinishPage(const Page& page, bool complete = true);

	/** @brief `page`'s place in the page table: its slice is its mip. */
	static uint32_t EntryX(const Page& page) { return static_cast<uint32_t>(page.x) & (kTableSize - 1); }
	static uint32_t EntryY(const Page& page) { return static_cast<uint32_t>(page.y) & (kTableSize - 1); }
	static uint32_t Entry(const Page& page);

	/** @brief True when `page` already shows from some tile, complete or not. */
	bool Published(const Page& page);

	/** @brief Sends the dirty page-table mips to the writes. */
	void UploadPageTable();

	/**
	 * @brief Marks every resident page whose tile overlaps the world rectangle stale: it keeps showing and rebakes
	 * into its own tile the next time it is requested.
	 */
	void InvalidateWorldRect(float minX, float minY, float maxX, float maxY);

	/** @brief Evicts every resident page and drops the bake queue. */
	void InvalidateAll();

	/** @brief InvalidateAll for a pool of a_tileRows rows, and sends the whole page table again: the GPU's no longer matches. */
	void ResetTable(uint32_t a_tileRows);

	/** @brief Replaces the request set with a readback's kRequestUints words. */
	void DecodeRequests(const uint32_t* data);

	/**
	 * @brief Mips to take off the upscaler's mip bias. It grows with each readback that asks for more tiles than the pool has, and
	 * shrinks while a sixteenth of them is free, so it rests in a steady view.
	 */
	float BiasEase() const { return biasEase; }

	/// What the pages did, summed over a window of TerrainPages' passes.
	struct Counters
	{
		uint32_t frames = 0, readbacks = 0, requested = 0, taken = 0, allocFailed = 0, lruEvicted = 0, rectEvicted = 0,
				 allEvicted = 0, entriesCleared = 0, finished = 0, incomplete = 0, skipped = 0, lodUploads = 0;
		uint32_t pending = 0, tilesUsed = 0, tilesReady = 0;  // at the end of the window
		std::array<uint32_t, 12> requestedPerMip{};           // last readback, ready pages included
		uint32_t stagingWaits = 0;                            // passes that planned nothing: no staging region was free
		uint32_t marked = 0;                                  // pages the feedback marked, ready ones included, over all readbacks
		uint32_t landPages = 0;                               // finished pages with loaded land in them
		std::array<uint32_t, 4> notDrawn{};                   // frames whose planned land was not drawn, by TerrainPages::NotDrawn
		uint32_t tileCount = 0;                               // the pool's size
	} counters;

	/** @brief The counters' window, which ends here. */
	Counters CloseWindow();

private:
	struct Tile
	{
		Page page{};
		bool used = false;
		bool ready = false;  // published in the page table
		uint32_t lastRequested = 0;
	};

	/// The view a readback's requests were marked from.
	struct View
	{
		float3 eye{};
		float3 forward{};
		float zoom = 0.0f;
	};
	/** @brief Whether two views ask for the same pages, but for the feedback's flicker. */
	static bool SameView(const View& a_first, const View& a_second);

	static uint64_t Key(uint32_t mip, int32_t x, int32_t y);
	/**
	 * @brief How much a page matters to `view`, lower first: its distance in page sides. The pages covering the most screen come first,
	 * and a coarse page before the fine ones over the same ground, which show it until they are baked.
	 */
	double Rank(const Page& page) const;
	uint32_t* TableEntry(const Page& page);

	/** @brief True once a tile's page has gone unrequested for kEvictAge readbacks. */
	bool Unrequested(const Tile& tile) const { return tile.lastRequested + kEvictAge <= readbackSerial; }

	/** @brief Frees a tile: clears its page-table entry when it still points there. */
	void Evict(uint32_t tileIndex);

	/**
	 * @brief A tile for `page`: a free one, else the one longest unrequested, if for kEvictAge readbacks and never from this view, else
	 * the one whose page ranks last, if behind `page`. -1 if none.
	 * A view can ask for more pages than there are tiles. A tile only ever goes to a page that ranks better, so the exchange ends.
	 */
	int32_t AllocateTile(const Page& page);

	TerrainVTPasses::Writes& writes;

	std::array<uint32_t, kTableSize * kTableSize * kMips> cpuTable{};
	uint32_t dirtyMips = 0;

	std::vector<Tile> tiles;
	std::unordered_map<uint64_t, uint32_t> resident;  // page key -> tile index
	std::vector<Page> pending;                        // requested, not baked, from the latest readback
	uint32_t readbackSerial = 0;
	float biasEase = 0.0f;
	View view;  // the first of the readbacks that share it (SameView)
	uint32_t viewSerial = 0;
};
