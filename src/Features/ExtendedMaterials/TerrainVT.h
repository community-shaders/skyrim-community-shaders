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
#include "TerrainVTCompress.h"

/**
 * @brief Landscape runtime virtual texture (sampling: ExtendedMaterialsTerrainVT.hlsli): a toroidal page table
 * over a BC7 tile pool, filled from depth feedback under an LRU. Any failure disables it with nulls bound.
 */
class TerrainVT
{
public:
	static constexpr uint32_t kMips = 12;  // EM_VT_MIPS
	static constexpr uint32_t kPageTexels = 128;
	static constexpr uint32_t kBorder = 8;                              // EM_VT_BORDER: absorbs an 8x anisotropic footprint (EM_VT_MAX_ANISO)
	static constexpr uint32_t kTileTexels = kPageTexels + 2 * kBorder;  // 144
	static_assert(kTileTexels == TerrainVTCompress::kTileTexels);
	// 4096 tiles (9216^2 BC7 x 4 slices, 340 MB): a 1440p view over the Whiterun farms requests about 2600 pages, and
	// about 3740 with DLAA's mip bias of -1.
	static constexpr uint32_t kTilesX = 64;  // EM_VT_TILES
	static constexpr uint32_t kTilesY = 64;  // EM_VT_TILES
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
	/// Tiles in demand (TileDemand) above which the upscaler's mip bias eases off, and below which it returns. The gap
	/// keeps the bias still in a steady view.
	static constexpr uint32_t kDemandHigh = kTilesX * kTilesY;
	static constexpr uint32_t kDemandLow = kDemandHigh * 15 / 16;
	/// Mips per readback. Demand stays high for kEvictAge readbacks after a turn, which moves the bias by only 1/16.
	static constexpr float kBiasEaseStep = 1.0f / 256.0f;
	/// Covers the strongest bias, about -2.6 with DLSS Ultra Performance.
	static constexpr float kMaxBiasEase = 3.0f;
	static constexpr uint32_t kPageTableSlot = 23;  // EM_VT_PAGE_TABLE_SLOT
	static constexpr uint32_t kPoolSlot = 105;      // EM_VT_POOL_SLOT
	static constexpr uint32_t kSamplerSlot = 7;
	static constexpr uint32_t kFeedbackDownscale = 8;

	/// Request buffer layout in uints: 4 header, kMips x 128 bitmap words, kMips x int2 window origins.
	static constexpr uint32_t kHeaderUints = 4;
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

	/** @brief Drops the feedback shader (it recompiles in the background) and evicts every page. */
	void ClearShaderCache();

	/** @brief True while the RVT has all its resources and shaders. */
	bool Enabled() const { return enabled && !shaderFailed && !compress.Failed(); }

	/**
	 * @brief Reads back a finished feedback frame and updates residency and the bake queue.
	 * @note Render thread, early in the frame, before TakeBakes. Evicts everything when the worldspace changes.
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
	std::vector<Page> TakeBakes(const std::function<bool(const Page&)>& bakeable);

	/**
	 * @brief Binds the scratch tile's render targets and a kTileTexels viewport.
	 * @return World rectangle (border included) the tile covers.
	 * @note The caller marks the engine's render target and viewport dirty afterwards (EndBakes does).
	 */
	WorldRect BeginPage(const Page& page);

	/**
	 * @brief Compresses the scratch tile into the BC7 pool and publishes the page-table entry.
	 * @param complete False when loaded land over the page was missing from the bake: the page shows, and
	 * bakes again while it is requested.
	 */
	void FinishPage(const Page& page, bool complete = true);

	/** @brief True when `page` already shows from some tile, complete or not. */
	bool Published(const Page& page);

	/** @brief Unbinds the scratch targets, uploads the page-table changes and marks the engine's render target and viewport dirty. */
	void EndBakes();

	/**
	 * @brief Marks every resident page whose tile overlaps the world rectangle stale: it keeps showing and rebakes
	 * into its own tile the next time it is requested.
	 */
	void InvalidateWorldRect(float minX, float minY, float maxX, float maxY);

	/** @brief Evicts every resident page and drops the bake queue. */
	void InvalidateAll();

	/**
	 * @brief The upscaler's mip bias, eased towards 0 while more tiles are in demand than the pool holds.
	 * @param mipBias SharedDataCB::MipBias, 0 or negative.
	 */
	float LimitMipBias(float mipBias) const { return std::min(mipBias + biasEase, 0.0f); }

	/** @brief Mips currently taken off the upscaler's bias. */
	float BiasEase() const { return biasEase; }

	/** @brief Binds the page table, pool and sampler to the pixel shader; nulls when disabled. */
	void Bind(ID3D11DeviceContext* context);

	/// Residency counters, summed over a window of a few seconds; the Debug section shows the last window.
	struct Counters
	{
		uint32_t frames = 0, readbacks = 0, requested = 0, taken = 0, allocFailed = 0, lruEvicted = 0, rectEvicted = 0,
				 allEvicted = 0, entriesCleared = 0, finished = 0, incomplete = 0, skipped = 0, cellChanges = 0, lodUploads = 0;
		uint32_t pending = 0, tilesUsed = 0, tilesReady = 0;  // at the end of the window
		std::array<uint32_t, 12> requestedPerMip{};           // last readback, ready pages included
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
	static uint32_t Entry(const Page& page);
	uint32_t* TableEntry(const Page& page);

	/** @brief Starts the feedback compile; true once ready. Sets shaderFailed on failure. */
	bool FeedbackShaderReady();

	/** @brief Decodes the newest readable staging buffer into the request set. */
	void ReadbackFeedback();

	/** @brief True once a tile's page has gone unrequested for kEvictAge readbacks. */
	bool Evictable(const Tile& tile) const { return tile.lastRequested + kEvictAge <= readbackSerial; }

	/**
	 * @brief Tiles needed to show every requested page: those no other page can take yet, and one per page without a tile.
	 * @param pagesWithoutTile Requested pages that have no tile.
	 */
	uint32_t TileDemand(uint32_t pagesWithoutTile) const;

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
	/** Written on the render thread, read by shader compile workers through Enabled(). */
	std::atomic<bool> shaderFailed = false;

	std::array<uint32_t, kTableSize * kTableSize * kMips> cpuTable{};
	uint32_t dirtyMips = 0;

	std::vector<Tile> tiles;
	std::unordered_map<uint64_t, uint32_t> resident;  // page key -> tile index
	std::vector<Page> pending;                        // requested, not baked, from the latest readback
	uint32_t readbackSerial = 0;
	float biasEase = 0.0f;

	struct ReadbackSlot
	{
		bool submitted = false;
		uint32_t frame = 0;
	};
	ReadbackSlot slots[3];

	RE::TESWorldSpace* lastWorldSpace = nullptr;
	std::chrono::steady_clock::time_point lastCountersLog{};
};
