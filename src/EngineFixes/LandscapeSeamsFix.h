#pragma once

#include "EngineFix.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/** @brief The quads whose seams the scene renderer draws. */
struct LandscapeSeamsDrawn
{
	struct Quad
	{
		int32_t x;  // QuadKey::x
		int32_t y;
		uint64_t version;  // another one when anything the seams read changes
	};
	uint64_t serial = 0;  // rises with each list
	std::vector<Quad> quads;
};

/** @brief Blends landscape textures across quad borders and lifts the six textures per quad limit. */
struct LandscapeSeamsFix : EngineFix
{
	std::string GetName() override { return "Landscape Seams Fix"; }

	Result Install() override;

	static LandscapeSeamsFix& GetInstance();
	/** @brief Start-up: the fix's rows in the holder table (Snapshot/Holders.h). */
	static bool RegisterHolders();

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

	/// A vertex's layer weights, a byte each: layers 0-3 in the first word from its low byte, 4-7 in the second.
	static_assert(MaxLayers == 8);
	using PackedWeights = std::array<std::array<uint32_t, 2>, GridVertices>;

	struct Resources
	{
		PackedWeights weights{};
		std::array<std::array<RE::NiSourceTexturePtr, TexturesPerExtra>, MaxExtraLayers> extras;
		QuadData quad{};
		/// Height maps of the borrowed layers, null where a layer has none.
		std::array<RE::NiSourceTexturePtr, MaxExtraLayers> displacements;
	};

	struct Quad
	{
		std::array<RE::TESLandTexture*, EngineLayers> slots{};
		Border border{};
		std::unique_ptr<WeightGrid> grid;
		RE::NiPointer<RE::BSGeometry> geometry;  // holder: LandscapeSeams.LoadedQuads
		std::shared_ptr<Resources> resources;
		uint64_t generation = 0;
		bool pbr = false;
		/// Neighbours' textures this quad borrows, null past the last; valid while extrasValid.
		std::array<RE::TESLandTexture*, MaxExtraLayers> extras{};
		bool extrasValid = false;
		/// Hash of the blend `resources` holds, 0 without one.
		size_t blendHash = 0;
	};

	/** @brief A quad of a cell whose land is not loaded. */
	struct BorderQuad
	{
		std::array<RE::TESLandTexture*, EngineLayers> slots{};
		Border border{};
	};

	struct Healed
	{
		QuadKey key;
		uint64_t generation = 0;
		size_t hash = 0;  // HashBlend of the rest
		bool active = false;
		bool pbr = false;
		uint32_t extraCount = 0;
		std::array<RE::TESLandTexture*, MaxExtraLayers> extras{};
		std::array<std::array<uint8_t, GridVertices>, MaxLayers> weights{};
	};

	/** @brief Lets go of a land record's geometry and blends before the game releases its 3D. Its borders stay known. Any thread. */
	void TESObjectLAND_Release3D(const RE::TESObjectLAND* a_land);
	/**
	 * @brief Forgets every quad: they name land textures, also of land that is no longer loaded. Main thread, before and after the game
	 * replaces its forms.
	 */
	void Forget();
	std::shared_ptr<const Resources> CaptureResources(RE::BSGeometry* a_geometry);
	/** @brief Any thread: changes after any quad's resources or loaded geometry do. Read it before CaptureResources. */
	uint64_t ResourceChanges() const { return changes.load(std::memory_order_acquire); }
	/** @brief Game thread: the scene renderer's seams, for what keeps a drawn copy of the land. */
	void SetDrawn(std::shared_ptr<const LandscapeSeamsDrawn> a_drawn) { drawn = std::move(a_drawn); }
	/** @brief Game thread. */
	const std::shared_ptr<const LandscapeSeamsDrawn>& GetDrawn() const { return drawn; }
	/** @brief Reads a newly set up land record's quads and rebuilds them and the neighbours they change. */
	void TESObjectLAND_SetupMaterial(RE::TESObjectLAND* a_land);
	/**
	 * @brief Lets loaded land blend toward a cell that is not loaded, as that cell's own land will once it loads.
	 * @param a_quads Quadrants 0 south-west, 1 south-east, 2 north-west, 3 north-east. Quads already known keep their data, but unloaded ones take the current season's PBR state.
	 * @return True when loaded land would draw the cell as TruePBR.
	 * @note Any thread.
	 */
	bool AddUnloadedCell(uint32_t a_worldSpace, int32_t a_cellX, int32_t a_cellY, const std::array<BorderQuad, 4>& a_quads);

	/**
	 * @brief Game thread, for the capture: the loaded quads as JSON, with their textures, whether each draws its blend, and how far its
	 * weights are from each neighbour's along the shared border. A large difference is a line on the ground.
	 */
	std::string DescribeQuads();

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
	/** @brief The build lane only: two at a time could install an older blend over a newer one. */
	void Rebuild(const std::vector<QuadKey>& a_keys);
	/** @brief Queues a_keys for the build lane. Any thread. */
	void QueueRebuild(const std::vector<QuadKey>& a_keys);
	/** @brief The build lane's pass. */
	void DrainRebuilds();

	std::shared_mutex mutex;
	std::unordered_map<QuadKey, Quad, QuadKeyHash> quads;
	std::unordered_map<RE::BSGeometry*, QuadKey> loadedQuads;
	uint32_t currentWorldSpace = 0;
	std::atomic<uint64_t> changes{ 0 };                // bumped under the unique lock after each change
	std::shared_ptr<const LandscapeSeamsDrawn> drawn;  // game thread
	// Quads waiting for the build lane.
	std::mutex queueMutex;
	std::unordered_set<QuadKey, QuadKeyHash> queuedKeys;
};
