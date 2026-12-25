#pragma once

#include "EngineFix.h"

#include <array>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/** @brief Blends landscape textures across quad borders and lifts the six textures per quad limit. */
struct LandscapeSeamsFix : EngineFix
{
	std::string GetName() override { return "Landscape Seams Fix"; }

	void Install() override;

	static LandscapeSeamsFix& GetInstance();

	static constexpr uint32_t GridSize = 17;
	static constexpr uint32_t GridVertices = GridSize * GridSize;
	static constexpr uint32_t PerimeterVertices = 64;
	static constexpr uint32_t EngineLayers = 6;
	static constexpr uint32_t MaxExtraLayers = 2;
	static constexpr uint32_t MaxLayers = EngineLayers + MaxExtraLayers;
	static constexpr uint32_t TexturesPerExtra = 3;
	static constexpr uint32_t FirstPSTexture = 117;
	static constexpr uint32_t NumPSTextures = 2 + MaxExtraLayers * TexturesPerExtra;

	static constexpr uint32_t BlendRadius = 3;

	struct QuadKey
	{
		uint32_t worldSpace = 0;
		int32_t x = 0;
		int32_t y = 0;

		bool operator==(const QuadKey&) const = default;
	};

	struct QuadKeyHash
	{
		size_t operator()(const QuadKey& a_key) const noexcept
		{
			uint64_t hash = a_key.worldSpace;
			hash = hash * 0x9E3779B97F4A7C15ull + static_cast<uint32_t>(a_key.x);
			hash = hash * 0x9E3779B97F4A7C15ull + static_cast<uint32_t>(a_key.y);
			return static_cast<size_t>(hash ^ (hash >> 32));
		}
	};

	using WeightGrid = std::array<std::array<uint8_t, GridVertices>, EngineLayers>;
	using Border = std::array<std::array<uint8_t, PerimeterVertices>, EngineLayers>;

	struct alignas(16) QuadData
	{
		float2 Origin;
		uint32_t Flags;
		uint32_t ExtraCount;
		float2 IsSnow;
		float2 SpecPower;
		float4 PBRParams[MaxExtraLayers];
		float4 GlintParams[MaxExtraLayers];
	};
	static_assert(sizeof(QuadData) == 96);

	struct Resources
	{
		winrt::com_ptr<ID3D11ShaderResourceView> weights;
		winrt::com_ptr<ID3D11ShaderResourceView> data;
		std::array<std::array<RE::NiSourceTexturePtr, TexturesPerExtra>, MaxExtraLayers> extras;
		/// Height maps of the borrowed layers, null where a layer has none.
		std::array<RE::NiSourceTexturePtr, MaxExtraLayers> displacements;
	};

	struct Quad
	{
		std::array<RE::TESLandTexture*, EngineLayers> slots{};
		Border border{};
		std::unique_ptr<WeightGrid> grid;
		RE::BSGeometry* geometry = nullptr;
		std::shared_ptr<Resources> resources;
		uint64_t generation = 0;
		bool pbr = false;
		/// Neighbours' textures this quad borrows, null past the last; valid while extrasValid.
		std::array<RE::TESLandTexture*, MaxExtraLayers> extras{};
		bool extrasValid = false;
		/// Hash of the blend `resources` holds, 0 without one.
		size_t blendHash = 0;
	};

	/** @brief A quad of a cell whose land is not loaded: its layers and their weights at its border vertices. */
	struct BorderQuad
	{
		std::array<RE::TESLandTexture*, EngineLayers> slots{};
		Border border{};
	};

	struct Healed
	{
		QuadKey key;
		uint64_t generation = 0;
		bool active = false;
		bool pbr = false;
		uint32_t extraCount = 0;
		std::array<RE::TESLandTexture*, MaxExtraLayers> extras{};
		std::array<std::array<uint8_t, GridVertices>, MaxLayers> weights{};
	};

	/** @brief Releases land geometry the engine has dropped. Runs every frame, also outside the world or with the shader cache off. */
	void Reset();
	/** @brief True when this land quad geometry has blend resources and its passes should carry the seams bit. */
	bool IsBlended(RE::BSGeometry* a_geometry);
	/** @brief Binds the quad's weights, quad data and borrowed textures to t117-t124. Render thread only, before the draw. */
	void Bind(RE::BSGeometry* a_geometry);
	/** @brief Height maps of the borrowed layers the last Bind bound (null where a layer has none), for terrain page bakes. Render thread only. */
	const std::array<ID3D11ShaderResourceView*, MaxExtraLayers>& GetBoundDisplacements() const { return boundDisplacements; }
	/** @brief Reads a newly set up land record's quads and rebuilds them and the neighbours they change. */
	void TESObjectLAND_SetupMaterial(RE::TESObjectLAND* a_land);
	/**
	 * @brief Lets loaded land blend toward a cell that is not loaded, as that cell's own land will once it loads.
	 * @param a_quads Quadrants 0 south-west, 1 south-east, 2 north-west, 3 north-east. Quads already known keep their data, but unloaded ones take the current season's PBR state.
	 * @return True when loaded land would draw the cell as TruePBR.
	 * @note Any thread.
	 */
	bool AddUnloadedCell(uint32_t a_worldSpace, int32_t a_cellX, int32_t a_cellY, const std::array<BorderQuad, 4>& a_quads);
	/** @brief Quads whose blend changed since the last call. */
	std::unordered_set<QuadKey, QuadKeyHash> TakeChangedQuads();

	/** @brief Index in Border of vertex (a_x, a_y), one of which is 0 or GridSize - 1. */
	static constexpr uint32_t PerimeterIndex(uint32_t a_x, uint32_t a_y)
	{
		if (a_y == 0)
			return a_x;
		if (a_y == GridSize - 1)
			return 17 + a_x;
		return (a_x == 0 ? 33 : 48) + a_y;
	}

private:
	struct Hooks;

	/// A quad meeting at a border vertex, and the vertex's index in its border.
	struct Sharer
	{
		const Quad* quad;
		uint32_t perimeter;
	};

	/** @brief The known quads that share border vertex (a_x, a_y) of the quad at a_key, itself excluded. */
	uint32_t FindSharers(const QuadKey& a_key, int a_x, int a_y, std::array<Sharer, 3>& a_out) const;
	/** @brief Chooses the textures a quad borrows: the heaviest foreign ones on its border that it can draw. */
	void SelectExtras(const QuadKey& a_key, Quad& a_quad) const;
	/** @brief Collects the loaded quads whose blend can change with a_changed, their borrowed textures chosen. Caller holds the lock. */
	std::vector<QuadKey> CollectRebuilds(const std::vector<QuadKey>& a_changed);
	void Heal(const QuadKey& a_key, const Quad& a_quad, Healed& a_out) const;
	std::shared_ptr<Resources> CreateResources(const Healed& a_healed) const;
	void Rebuild(const std::vector<QuadKey>& a_keys);

	std::shared_mutex mutex;
	std::unordered_map<QuadKey, Quad, QuadKeyHash> quads;
	std::unordered_map<RE::BSGeometry*, QuadKey> loadedQuads;
	std::vector<RE::BSGeometry*> retiredGeometry;
	std::unordered_set<QuadKey, QuadKeyHash> changedQuads;
	std::array<ID3D11ShaderResourceView*, MaxExtraLayers> boundDisplacements{};
	/// Keeps boundDisplacements alive until the next Bind: a rebuild on another thread may drop the quad's resources.
	std::shared_ptr<Resources> boundResources;
	uint32_t currentWorldSpace = 0;
};
