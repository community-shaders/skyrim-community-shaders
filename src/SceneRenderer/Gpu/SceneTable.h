#pragma once

#include "SceneRenderer/Api/LightRecords.h"
#include "SceneRenderer/Gpu/PlacementRows/BillboardRow.h"
#include "SceneRenderer/Gpu/SceneTreeQueries.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "Simulation/Publication.h"

#include <ankerl/unordered_dense.h>

#include <functional>

namespace RE
{
	class BSGeometry;
	class NiAVObject;
}

/**
 * @brief The simulation publication's scene family. It publishes the half of a placement row that the actor and object families don't:
 * the sun entry, the LOD fade node and the forward sort key. It also publishes placements, shading inputs, bounds and lights.
 *
 * The composer's lane takes what the hooks logged (ScenePublish.h, SceneValueLane.h). At each sampling job's cut it makes an immutable
 * table, so the job reads no engine memory while the engine edits the scene.
 */
namespace SceneRenderer::ScenePublish
{
	/** @brief sunEntry, lodFadeNode and forwardSort. */
	inline constexpr std::size_t kHalfFloats = 12;
	static_assert(offsetof(BindlessPlacement, forwardSort) + 16 == sizeof(BindlessPlacement) && offsetof(BindlessPlacement, sunEntry) + kHalfFloats * 4 == sizeof(BindlessPlacement));

	struct OtherHalf
	{
		float half[kHalfFloats];
		float layerFade[4];  // for a geometry with a layer row (WriteLayer)
	};

	struct Entry
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		RE::NiPointer<RE::NiAVObject> listedRoot;
		bool layer = false;
	};

	/** @brief The geometry and its listed root. A geometry can be kept twice, as a mover and as a root's dependent. */
	using EntryKey = std::pair<const void*, const void*>;
	struct EntryKeyHash
	{
		using is_avalanching = void;
		std::uint64_t operator()(const EntryKey& a_key) const noexcept
		{
			return ankerl::unordered_dense::hash<std::uint64_t>{}(reinterpret_cast<std::uintptr_t>(a_key.first) ^
																  (reinterpret_cast<std::uintptr_t>(a_key.second) * 0x9E3779B97F4A7C15ull));
		}
	};

	/** @brief FrameValues' kept geometries at one plan. */
	struct Kept
	{
		std::vector<Entry> entries;  // the first of two equal ones counts
		std::uint64_t version = 0;
		Kept() = default;
		Kept(const Kept&) = delete;
		Kept& operator=(const Kept&) = delete;
		/** @brief Hands the engine references to the retire lane. */
		~Kept();
	};

	/** @brief An in-world geometry's transform half, for one without an actor or object record. */
	struct Placement
	{
		float transform[28]{};
		PlacementRows::Turn turn;   // under billboards. transform then holds the unturned values
		bool drawnIsWorld = false;  // LOD: the draw's previous world is the current one
		// Palette rows of a skin that no actor record has (a book's pages, an NPC's written skins).
		std::shared_ptr<const std::vector<std::array<float, 4>>> palette;
	};

	struct SceneValues;

	/** @brief The scene's values as of one cut. Immutable. */
	struct SceneTable
	{
		std::shared_ptr<const SceneValues> values;
		// Since the table before: the move keys of kept rows whose other half changed, and the geometries whose placement was written.
		std::shared_ptr<const std::vector<const void*>> changed, placed;
		std::uint64_t number = 0;
		std::uint64_t floor = 0;  // every attach numbered below it is in it

		/** @brief a_out is unusable unless Known. a_layer: the geometry has a layer row. */
		ChainState Compose(const void* a_geometry, const void* a_listedRoot, bool a_layer, OtherHalf& a_out) const;
		/** @brief What Compose found missing, for a log. */
		std::string ExplainCompose(const void* a_geometry, const void* a_listedRoot) const;
		std::string ExplainBound(const void* a_node) const;
		ChainState Missing(const void* a_object) const;
		/** @brief Null in a_out unless Known. Pending until the engine's world update has placed a new geometry. */
		ChainState PlacementOf(const void* a_geometry, const Placement*& a_out) const;
		/** @brief a_geometry is the property's: if it left the world, so did the property. */
		ChainState ShadingOf(const void* a_property, const void* a_geometry, LightingShadingInputs& a_out) const;
		/** @brief Centre and radius of a watched node. */
		ChainState BoundOf(const void* a_node, float (&a_out)[4]) const;
	};

	struct SceneStep
	{
		static constexpr auto kFamily = Simulation::Publication::Family::Scene;
		// By BSLight, as of the seal: those queued for the shadow scene node's lists and not for removal.
		using Lights = ankerl::unordered_dense::map<const void*, LightRecord>;
		std::shared_ptr<const Lights> lights;  // null before the first seal
	};

	/** @brief At plugin load, after Simulation::Publication::Install. */
	void InstallScene();

	/** @brief Called once with a cut's table, never null. It runs on the lane ahead of frame work, so it only copies. */
	using TableReader = std::function<void(const std::shared_ptr<const SceneTable>&)>;

	/** @brief Main thread, after adopting a sampling job's plans. The lane makes the job's table and calls a_reader, then the followers' readers. Never waits. */
	void SendCut(TableReader a_reader);

	/** @brief Called on the main thread before each cut is sent. Returns a reader of its table, or an empty one. */
	using CutFollower = TableReader (*)();
	/** @brief At install, before the first cut. */
	void FollowCuts(CutFollower a_follower);

	/** @brief The sampling job, when FrameValues' kept set changed. */
	void Keep(std::shared_ptr<const Kept> a_kept);

	/** @brief Main thread, for diagnostics. May be null. */
	std::shared_ptr<const SceneTable> NewestTable();

	enum class ReadKind : std::uint8_t
	{
		Mover,
		Written,  // a written item
		Root      // a root's dependent
	};

	/** @brief Any thread. A row's other half could not be composed. */
	void NoteMissing(ReadKind a_kind) noexcept;
}
