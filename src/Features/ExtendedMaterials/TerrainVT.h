#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <d3d11_1.h>
#include <functional>
#include <future>
#include <memory>
#include <unordered_map>
#include <vector>

#include "Buffer.h"
#include "ORGTerrainVT.h"
#include "TerrainVTCompress.h"

/**
 * @brief Landscape runtime virtual texture (sampling: ExtendedMaterialsTerrainVT.hlsli): a toroidal page table
 * over a BC3 tile pool, filled from depth feedback under an LRU. Any failure disables it with nulls bound.
 */
class TerrainVT
{
public:
	static constexpr uint32_t kMips = 12;  // EM_VT_MIPS
	static constexpr uint32_t kPageTexels = 128;
	static constexpr uint32_t kBorder = 8;                              // EM_VT_BORDER: absorbs an 8x anisotropic footprint (EM_VT_MAX_ANISO)
	static constexpr uint32_t kTileTexels = kPageTexels + 2 * kBorder;  // 144
	static_assert(kTileTexels == TerrainVTCompress::kTileTexels);
	static constexpr uint32_t kTilesX = 64;  // EM_VT_TILES
	/// D3D11's rows, and the most the graph's pool has (ORGTerrainVT::TileRows). A 1440p view of open terrain requests about 3000 pages.
	static constexpr uint32_t kTilesY = 64;
	static constexpr uint32_t kTableSize = 64;
	static constexpr uint32_t kSlices = TerrainVTCompress::kSlices;
	/// Mip 0 texel, world units.
	static constexpr double kTexel0 = 0.125;
	/// Bakes per frame: kBakesPerFrame, plus one per kBacklogPerBake pages still queued, up to kMaxBakesPerFrame.
	static constexpr uint32_t kBakesPerFrame = 16;
	static constexpr uint32_t kBacklogPerBake = 16;
	static constexpr uint32_t kMaxBakesPerFrame = 24;
	/// Readbacks a tile must go unrequested before it can be evicted. The 1/8-res feedback flickers
	/// between neighbouring pages, so a shorter age evicts pages still on screen.
	static constexpr uint32_t kEvictAge = 16;
	static constexpr uint32_t kPageTableSlot = 23;  // EM_VT_PAGE_TABLE_SLOT
	static constexpr uint32_t kPoolSlot = 32;       // EM_VT_POOL_SLOT
	static constexpr uint32_t kSamplerSlot = 7;
	static constexpr uint32_t kFeedbackDownscale = 8;

	/// Request buffer layout in uints: 8 header, kMips x 128 bitmap words, kMips x int2 window origins.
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

	/** @brief Creates the page table, pool, scratch tile, feedback buffers and sampler. A failure disables the RVT. */
	void SetupResources();

	/**
	 * @brief In graph mode, in place of SetupResources: keeps the residency here, for TerrainPages' lane, which owns it from then on. The page
	 * table's changes go to a_writes.
	 */
	void SetupGraph(ORGTerrainVT::Writes& a_writes, uint32_t a_tileRows);

	/** @brief Drops the feedback shader (it recompiles in the background) and evicts every page. */
	void ClearShaderCache();

	/** @brief True while the RVT has all its resources and shaders. */
	bool Enabled() const { return enabled && (graph || (!shaderFailed && !compress.Failed())); }

	/** @brief True when ORGTerrainVT holds the GPU side (SetupGraph). */
	bool OnGraph() const { return graph; }

	/**
	 * @brief Reads back a finished feedback frame and updates residency and the bake queue.
	 * @note D3D11, early in the frame, before TakeBakes. Evicts everything when the worldspace changes.
	 */
	void Update();

	/**
	 * @brief Dispatches the feedback pass over the scene depth.
	 * @param depth Shader resource view of the main depth buffer, after the main geometry pass.
	 * @note The depth must not be bound as a depth target. Binds the engine per-frame buffer at CS b12 and the
	 * shared and feature data at b5/b6 for the pass; restores the CS state it touched.
	 */
	void DispatchFeedback(ID3D11ShaderResourceView* depth);

	/**
	 * @brief Pages to bake this frame, coarse mips first then nearest the camera, within the frame's bake
	 * budget. Their tiles are reserved. A page `bakeable` refuses stays requested without taking budget or a
	 * tile, and returns on a later frame; selection stops when no tile can be freed.
	 */
	std::vector<Page> TakeBakes(float2 eye, const std::function<bool(const Page&)>& bakeable);

	/**
	 * @brief Binds the scratch tile's render targets and a kTileTexels viewport.
	 * @return World rectangle (border included) the tile covers.
	 * @note The caller marks the engine's render target and viewport dirty afterwards (EndBakes does).
	 */
	WorldRect BeginPage(const Page& page);

	/**
	 * @brief Compresses the scratch tile into the BC3 pool and publishes the page-table entry.
	 * @param complete False when loaded land over the page was missing from the bake: the page shows, and
	 * bakes again while it is requested.
	 */
	void FinishPage(const Page& page, bool complete = true);

	/** @brief `page`'s place in the page table: its slice is its mip. */
	static uint32_t EntryX(const Page& page) { return static_cast<uint32_t>(page.x) & (kTableSize - 1); }
	static uint32_t EntryY(const Page& page) { return static_cast<uint32_t>(page.y) & (kTableSize - 1); }
	/** @brief The entry that shows `page` from its tile. */
	static uint32_t Entry(const Page& page);

	/** @brief True when `page` already shows from some tile, complete or not. */
	bool Published(const Page& page);

	/** @brief Sends the page-table changes on: to the GPU, or in graph mode to the writes of SetupGraph. */
	void FlushPageTable()
	{
		if (dirtyMips)
			UploadPageTable();
	}

	/** @brief Unbinds the scratch targets, uploads the page-table changes and marks the engine's render target and viewport dirty. */
	void EndBakes();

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

	/** @brief Starts a new window of the counters, with the last one in `shown`. */
	void CloseWindow();

	/** @brief Binds the page table, pool and sampler to the pixel shader; nulls when disabled. */
	void Bind(ID3D11DeviceContext* context);

	/// Residency counters, summed over a window of a few seconds; the Debug section shows the last window.
	struct Counters
	{
		uint32_t frames = 0, readbacks = 0, requested = 0, taken = 0, allocFailed = 0, lruEvicted = 0, rectEvicted = 0,
				 allEvicted = 0, entriesCleared = 0, finished = 0, incomplete = 0, skipped = 0, cellChanges = 0, lodUploads = 0;
		uint32_t pending = 0, tilesUsed = 0, tilesReady = 0;  // at the end of the window
		std::array<uint32_t, 12> requestedPerMip{};           // last readback, ready pages included
		uint32_t stagingWaits = 0;                            // lane passes that planned nothing: no staging region was free
		uint32_t firstShown = 0;                              // finished pages that showed nothing before
		uint32_t blocks = 0, directBlocks = 0, coarseBlocks = 0;  // feedback blocks: all, without a page, with a coarser one
		// At the end of the window, over its firstShown: from the first request to the bake, milliseconds. And the pool's size.
		float delayMedian = 0.0f, delayP95 = 0.0f, delayMax = 0.0f;
		uint32_t tileCount = 0;
	} counters, shown;

private:
	struct Tile
	{
		Page page{};
		bool used = false;
		bool ready = false;  // published in the page table
		uint32_t lastRequested = 0;
	};

	using ShaderFuture = std::shared_future<ID3D11DeviceChild*>;

	static uint64_t Key(uint32_t mip, int32_t x, int32_t y);
	uint32_t* TableEntry(const Page& page);

	/** @brief Starts the feedback compile; true once ready. Sets shaderFailed on failure. */
	bool FeedbackShaderReady();

	/** @brief Decodes the newest readable staging buffer into the request set. */
	void ReadbackFeedback();

	/** @brief Frees a tile: clears its page-table entry when it still points there. */
	void Evict(uint32_t tileIndex);

	/** @brief A free tile, or the oldest not requested in the last kEvictAge readbacks; -1 if none. */
	int32_t AllocateTile();

	/** @brief Uploads the dirty page-table mips. */
	void UploadPageTable();

	std::unique_ptr<Texture2D> pageTable;
	std::unique_ptr<Texture2D> pool;
	std::unique_ptr<Texture2D> scratch;
	winrt::com_ptr<ID3D11RenderTargetView> scratchRTV[kSlices];
	TerrainVTCompress compress;
	std::unique_ptr<Buffer> requestBuffer;
	std::unique_ptr<Buffer> readback[3];
	winrt::com_ptr<ID3D11SamplerState> sampler;
	winrt::com_ptr<ID3D11DeviceContext1> context1;
	ShaderFuture feedbackCS;
	bool enabled = false;
	bool graph = false;
	ORGTerrainVT::Writes* writes = nullptr;  // graph mode
	/** Written on the render thread, read by shader compile workers through Enabled(). */
	std::atomic<bool> shaderFailed = false;

	std::array<uint32_t, kTableSize * kTableSize * kMips> cpuTable{};
	uint32_t dirtyMips = 0;

	std::vector<Tile> tiles;
	std::unordered_map<uint64_t, uint32_t> resident;  // page key -> tile index
	std::vector<Page> pending;                        // requested, not baked, from the latest readback
	uint32_t readbackSerial = 0;
	std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> asked;  // pages without a published tile, and when first requested
	std::vector<float> delays;                                                  // of the window's firstShown

	struct ReadbackSlot
	{
		bool submitted = false;
		uint32_t frame = 0;
	};
	ReadbackSlot slots[3];

	RE::TESWorldSpace* lastWorldSpace = nullptr;
	std::chrono::steady_clock::time_point lastCountersLog{};
};
