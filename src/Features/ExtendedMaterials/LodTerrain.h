#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "Buffer.h"

/**
 * @brief LAND layers and heights of a toroidal window of cells around the camera, which the RVT bakes under LOD
 * land (TerrainVTLodBake.ps.hlsl) and objects blend into the ground by (ExtendedMaterialsLodTerrain.hlsli). A worker
 * reads LAND and decodes layers to 256^2; the render thread uploads.
 */
class LodTerrain
{
public:
	static constexpr int32_t kCells = 32;  // EM_LOD_TERRAIN_CELLS, a power of two
	static constexpr uint32_t kQuadVertices = 17;
	static constexpr uint32_t kSlotTexels = 2 * kQuadVertices;
	static constexpr uint32_t kLayers = 6;
	static constexpr uint32_t kPaletteSize = 128;
	static constexpr uint32_t kPaletteResolution = 256;
	static constexpr uint32_t kPaletteMips = 9;
	/// Array slices per palette slice: the layer's diffuse, then its normal map.
	static constexpr uint32_t kPaletteLayers = 2;
	static constexpr uint32_t kDataSlot = 27;
	static constexpr uint32_t kPaletteSlot = 28;
	static constexpr uint32_t kConstantSlot = 13;
	/// Finished worker jobs uploaded a frame: cells are 20 KB, palette slices 700 KB.
	static constexpr uint32_t kCellUploadsPerFrame = 16;
	static constexpr uint32_t kPaletteUploadsPerFrame = 1;
	/// Camera distance in cells from the window centre that moves the window.
	static constexpr int32_t kRecentreCells = 4;  // With kCells, bounds EM_LOD_TERRAIN_SNAP_CELLS + EM_LOD_TERRAIN_SNAP_FADE_CELLS in ExtendedMaterialsLodTerrain.hlsli

	~LodTerrain();

	/** @brief Creates the data texture, the palette, the constant buffer, and starts the worker. */
	void SetupResources();

	/**
	 * @brief In graph mode, in place of SetupResources: starts the worker, and sends every write to ORGTerrainVT, which holds the
	 * data, the palette and the constants. ORGTerrainVT must be set up.
	 */
	void SetupGraph();

	/** @brief Moves the window with the camera, queues the cells it gains, uploads finished work. Render thread, once a frame. */
	void Update();

	/**
	 * @brief The worldspace whose LAND the player's exterior cell uses (parents that share land data), or null indoors. In graph
	 * mode, as Extended Materials' snapshot block captured it.
	 */
	static RE::TESWorldSpace* CurrentLandWorldSpace();

	/**
	 * @brief Binds the data, the palette and the window to the pixel shader, and with `vertex` the data and the window
	 * to the vertex shader (the bake's, and LOD land's), whose b13 other shaders (RunGrass) also use.
	 */
	void Bind(ID3D11DeviceContext* context, bool vertex = true);

	/**
	 * @brief Binds the data for a page bake over the tile at world `minimum`, border included, of `side` units:
	 * TerrainVTLodBake.ps.hlsl, and the replayed passes, whose vertex shader takes the minimum minus the camera.
	 */
	void BindForBake(ID3D11DeviceContext* context, float2 minimum, float2 minimumFromEye, float side);

	/**
	 * @brief Binds the data for a LOD land draw, whose vertex shader snaps to the LAND heights: with the current
	 * camera offset, which the Lighting vertex shader has no buffer for.
	 */
	void BindForLodLand(ID3D11DeviceContext* context);

	/** @brief True when the resources could not be created; page bakes need the window constants. */
	bool Failed() const { return !cb && !graph; }

	/** @brief The absolute cells whose LAND data finished uploading since the last call. */
	std::vector<std::pair<int32_t, int32_t>> TakeUploadedCells();

	/// The constants: LodTerrain in ExtendedMaterialsLodTerrain.hlsli, and the bindless builds' rows of LodTerrainConstants.
	struct alignas(16) WindowCB
	{
		float4 Window;  // xy: window corner (absolute world units), z: 1 when the window holds data, w: 1 to height-blend layers
		int32_t Cell[4];
		float4 VTBakeRect;                   // terrain virtual texture bake: xy world minimum of the tile (border included), zw its size
		float4 VTBakeEyeRect;                // VTBakeRect with xy minus the camera
		float4 CameraPosAdjust;              // the draws' camera offset, for LOD land's vertex shader
		float4 SpecPower[kPaletteSize / 4];  // specular power of palette slice s in [s / 4][s % 4]
		float4 Pbr[kPaletteSize];            // TruePBR palette slice s: its RMAOS map's mean times (roughness scale, 1, 1, specular level); 0 for a legacy set
	};
	STATIC_ASSERT_ALIGNAS_16(WindowCB);

	/**
	 * @brief `texels` unloaded data texels. Zero weights: an unfilled slot blends nothing and keeps the LOD diffuse. Its elevation
	 * is the no-heights sentinel: cell (0, 0) matches the zero key before its upload, and must not read as ground at z 0.
	 */
	static std::vector<uint32_t> UnloadedTexels(size_t texels);

private:

	struct LoadRequest
	{
		uint64_t id;
		int32_t x, y;
	};
	struct ReleaseRequest
	{
		uint64_t id;
	};
	struct ResetRequest
	{
		RE::TESWorldSpace* worldSpace;
	};
	using Request = std::variant<LoadRequest, ReleaseRequest, ResetRequest>;

	/// A palette slice to upload: per palette layer, kPaletteMips mips of RGBA8, largest first.
	struct PaletteJob
	{
		uint32_t slice;
		uint8_t specularExponent;
		float4 pbr;
		std::vector<uint8_t> pixels;
	};
	/// A cell's texels: kSlotTexels^2 vertex texels and 2x2 quads of two texels each, as the shader reads them.
	struct CellJob
	{
		uint64_t id;
		int32_t x, y;
		bool hasLand = false;
		std::vector<uint32_t> vertices;  // uint4 per texel
		std::array<uint32_t, 32> quads{};
	};
	using Job = std::variant<PaletteJob, CellJob>;

	/// Raw LAND layers of one cell.
	struct LandRecord
	{
		struct Layer
		{
			RE::FormID texture = 0;
			uint16_t order = 0;
			std::array<uint8_t, kQuadVertices * kQuadVertices> weight{};
		};
		struct Quad
		{
			RE::FormID base = 0;
			std::vector<Layer> layers;
		};
		std::array<Quad, 4> quads;
		std::array<uint8_t, 33 * 33 * 3> colors{};
		bool hasColors = false;
		/// VHGT heights, world units, row 0 south; kNoHeight without a VHGT.
		std::array<float, 33 * 33> heights{};
	};

	/// Elevation of a vertex whose cell has no heights; the shader reads anything this low as no ground.
	static constexpr float kNoHeight = -1e38f;

	enum class CellState
	{
		Requested,
		Loaded,
	};
	struct CellEntry
	{
		uint64_t id;
		CellState state;
	};

	void WorkerLoop(std::stop_token stop);
	bool ReadLand(RE::TESWorldSpace* worldSpace, int32_t x, int32_t y, LandRecord& out);
	uint8_t AcquireLayer(RE::FormID landTexture, std::vector<uint8_t>& acquired);
	void Release(uint64_t id);
	CellJob BuildCell(const LoadRequest& request, const LandRecord& land, std::vector<uint8_t>& acquired);

	void Post(Request request);
	void Upload(PaletteJob& job);
	void Upload(CellJob& job);
	/** @brief Resets every data slot to unloaded: zero layer weights and the no-heights sentinel. */
	void ClearData();
	/** @brief Resets cell (x, y)'s data slot to unloaded. */
	void ClearSlot(int32_t x, int32_t y);
	/** @brief Writes a box of the data texture (the whole of it when a_box is null). */
	void WriteData(const D3D11_BOX* a_box, const void* a_bytes, uint32_t a_rowPitch);
	/** @brief Sends cbData to the constant buffer, or to ORGTerrainVT in graph mode. */
	void WriteConstants();
	static uint32_t Key(int32_t x, int32_t y) { return (static_cast<uint32_t>(x) & 0xFFFF) | (static_cast<uint32_t>(y) << 16); }

	std::unique_ptr<Texture2D> data;
	std::unique_ptr<Texture2D> palette;
	std::unique_ptr<ConstantBuffer> cb;
	// Graph mode: ORGTerrainVT holds the GPU side.
	bool graph = false;

	// Render thread.
	RE::TESWorldSpace* worldSpace = nullptr;
	int32_t corner[2]{};
	bool placed = false;
	uint64_t nextId = 1;
	std::unordered_map<uint32_t, CellEntry> cells;
	std::vector<std::pair<int32_t, int32_t>> uploadedCells;
	WindowCB cbData{};

	// Shared with the worker.
	std::mutex mutex;
	std::condition_variable_any wake;
	std::deque<Request> requests;
	std::deque<Job> jobs;

	// Worker only.
	RE::TESWorldSpace* workerWorldSpace = nullptr;
	std::unordered_map<RE::TESFile*, RE::TESFile*> duplicates;
	std::array<uint32_t, kPaletteSize> paletteRefs{};
	std::array<RE::FormID, kPaletteSize> paletteOwner{};
	std::unordered_map<RE::FormID, uint8_t> paletteSlots;
	std::unordered_set<RE::FormID> failedTextures;

	std::unordered_map<uint64_t, std::vector<uint8_t>> cellRefs;

	std::jthread worker;
};
