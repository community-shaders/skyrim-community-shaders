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

private:
	using ShaderFuture = std::shared_future<ID3D11DeviceChild*>;

	/** @brief The bake shader of `descriptor`, or nullptr while it compiles or after it failed. */
	ID3D11DeviceChild* GetBakeShader(std::unordered_map<uint32_t, ShaderFuture>& shaders, uint32_t descriptor, const char* profile, const char* entry);

	/** @brief The LOD background shaders, or false while they compile; sets lodFailed when one failed. */
	bool LodShadersReady();

	/** @brief Evicts the pages over land cells that were loaded or unloaded, or hide other quads, since the last call. */
	void TrackLoadedCells(TerrainVT& terrainVT);

	/** @brief False when a loaded quad the game does not hide lies under the page and has no pass this frame (`drawnQuads`, CellKey of quad indices). */
	bool PassesCoverPage(const TerrainVT::Page& page, const LodTerrain& lodTerrain, const std::unordered_set<uint32_t>& drawnQuads) const;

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

	/// Absolute cells of the TES grid that are attached and have land, with the quads they hide (landHideFlags).
	std::unordered_map<uint32_t, uint8_t> loadedCells;
	uint64_t bakedContentKey = 0;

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
