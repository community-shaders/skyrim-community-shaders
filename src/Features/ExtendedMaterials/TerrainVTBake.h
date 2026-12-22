#pragma once

#include <atomic>
#include <d3d11_1.h>
#include <functional>
#include <future>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "LodTerrain.h"
#include "TerrainVT.h"

/**
 * @brief Bakes RVT pages: LOD land layers as background, then the overlapping Terrain Blending passes replayed
 * from above with EM_VT_BAKE variants. Fine pages wait until every loaded quad under them drew this frame.
 */
class TerrainVTBake
{
public:
	/// A terrain quad's draw this frame: a key that changes with its geometry or position, and its world bounds.
	struct TerrainPass
	{
		uint64_t key;
		float minX;
		float minY;
		float maxX;
		float maxY;
	};

	/// Pages up to this mip are held back while a loaded quad they cover has no pass this frame; coarser ones
	/// show and bake again once every such quad has one.
	static constexpr uint32_t kStrictMips = 7;
	/// Terrain quad side, world units: a cell is two quads wide.
	static constexpr double kQuadUnits = 2048.0;
	static constexpr double kCellUnits = 4096.0;

	/** @brief Creates the render states and the sampler; starts the LOD background shader compiles. */
	void SetupResources();

	/** @brief Drops every bake shader (they recompile in the background) and forgets the loaded cells. */
	void ClearShaderCache();

	/** @brief True while pages bake; State::Draw then calls ShaderHacks. */
	bool IsBaking() const { return baking; }

	/** @brief True when pages cannot bake: the bake states could not be created or a LOD bake shader failed to
	 *  compile. Shaders still compiling are not a failure. ClearShaderCache clears a compile failure. */
	bool Failed() const { return lodFailed; }

	/**
	 * @brief Redirects the draw being replayed into the page being baked, with the bake shaders of
	 * the draw's permutation. A draw whose shaders are not compiled yet draws nothing and marks the page incomplete.
	 */
	void ShaderHacks();

	/**
	 * @brief Bakes the pages TerrainVT hands out this frame.
	 * @param passes The terrain passes drawn this frame.
	 * @param contentKey Anything that changes what a page holds (blend settings); a change evicts every page.
	 * @param draw Draws passes[index] through the engine.
	 * @note Render thread, before the terrain passes draw. Restores the D3D state it changes and
	 * marks the engine's render target, viewport, raster and blend state dirty.
	 */
	void Bake(TerrainVT& terrainVT, LodTerrain& lodTerrain, const std::vector<TerrainPass>& passes,
		uint64_t contentKey, const std::function<void(size_t index)>& draw);

	/// A loaded land quad Drawcall Limit Fix draws: its centre, and a version that moves with its material or its objects.
	struct GraphQuad
	{
		float x;
		float y;
		uint64_t version;
	};

	/**
	 * @brief Graph mode: this frame's pages, whose LOD land ORGTerrainVT draws and whose loaded land Drawcall Limit Fix draws. As in
	 * Bake, a fine page waits until every loaded quad under it draws, by the quads of the last SetGraphQuads.
	 * @param landCells The absolute cells of the TES grid that are attached and have land.
	 * @param contentKey As Bake's.
	 */
	std::vector<TerrainVT::Page> TakeGraphPages(TerrainVT& terrainVT, float2 eye, const std::vector<std::pair<int32_t, int32_t>>& landCells, uint64_t contentKey);

	/**
	 * @brief Graph mode: the loaded quads the installed land draws hold, once they moved. A quad that came or went, or whose version changed, as
	 * when a finer texture mip arrived, marks the pages over it stale.
	 */
	void SetGraphQuads(TerrainVT& terrainVT, const std::vector<GraphQuad>& a_quads);

	/** @brief Graph mode: whether a drawn quad reaches into the page's tile, border included. */
	bool GraphQuadsUnder(const TerrainVT::Page& page) const;
	std::size_t GraphQuadCount() const { return graphQuadKeys.size(); }

	/** @brief What a page of TakeGraphPages can be finished as. */
	enum class GraphBake
	{
		Complete,    // every loaded quad under it is in the bake
		Incomplete,  // some are missing, but a coarse page shows until it bakes again
		Wait,        // it stays requested
	};

	/** @brief Graph mode: what `page` holds. a_landDrawn says whether the frame's land draws ran. */
	GraphBake GraphBakeOf(TerrainVT& terrainVT, const TerrainVT::Page& page, bool a_landDrawn) const;

	/** @brief The absolute cells of the TES grid that are attached and have land. Game state: the capture point, or D3D11's render thread. */
	static std::vector<std::pair<int32_t, int32_t>> LoadedLandCells();

private:
	using ShaderFuture = std::shared_future<ID3D11DeviceChild*>;

	/** @brief The bake shader of `descriptor`, or nullptr while it compiles or after it failed. */
	ID3D11DeviceChild* GetBakeShader(std::unordered_map<uint32_t, ShaderFuture>& shaders, uint32_t descriptor, const char* profile, const char* entry);

	/** @brief The LOD background shaders, or false while they compile; sets lodFailed when one failed. */
	bool LodShadersReady();

	/** @brief Evicts the pages over land cells that were loaded or unloaded since the last call; a_cells are the loaded ones now. */
	void TrackLoadedCells(TerrainVT& terrainVT, const std::vector<std::pair<int32_t, int32_t>>& a_cells);

	/** @brief False when a loaded quad over the page's interior has no pass this frame (`drawnQuads`, CellKey of quad indices). */
	bool PassesCoverPage(const TerrainVT::Page& page, const std::unordered_set<uint32_t>& drawnQuads) const;

	/** @brief Saves the state the bake changes. */
	void BeginBake();

	/** @brief Restores what BeginBake saved and marks the engine's state dirty. */
	void EndBake();

	/** @brief Draws the LOD land layers over the whole tile. */
	void DrawLodBackground(LodTerrain& lodTerrain, const TerrainVT::WorldRect& rect);

	static uint32_t CellKey(int32_t x, int32_t y) { return (static_cast<uint32_t>(x) & 0xFFFF) | (static_cast<uint32_t>(y) << 16); }

	winrt::com_ptr<ID3D11DepthStencilState> depthState;
	winrt::com_ptr<ID3D11RasterizerState> rasterState;
	winrt::com_ptr<ID3D11SamplerState> lodSampler;

	ShaderFuture lodVS;
	ShaderFuture lodPS;
	/// Written on the render thread, read by shader compile workers through Failed().
	std::atomic<bool> lodFailed = false;
	std::unordered_map<uint32_t, ShaderFuture> vertexShaders;
	std::unordered_map<uint32_t, ShaderFuture> pixelShaders;

	/// Absolute cells of the TES grid that are attached and have land.
	std::unordered_set<uint32_t> loadedCells;
	uint64_t bakedContentKey = 0;

	/// Graph mode: the drawn quads (CellKey of quad indices) and their versions.
	std::unordered_map<uint32_t, uint64_t> graphQuads;
	std::unordered_set<uint32_t> graphQuadKeys;

	// Bake session state; ShaderHacks reads these.
	TerrainVT* vt = nullptr;
	LodTerrain* lod = nullptr;
	TerrainVT::Page currentPage{};
	bool baking = false;
	bool bakeIncomplete = false;

	winrt::com_ptr<ID3D11DepthStencilState> savedDepthState;
	UINT savedStencilRef = 0;
	winrt::com_ptr<ID3D11Buffer> savedVSConstants;
	winrt::com_ptr<ID3D11Buffer> savedPSConstants;
	winrt::com_ptr<ID3D11ShaderResourceView> savedPSViews[2];
};
