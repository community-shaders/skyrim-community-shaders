#pragma once

#include "RenderGraph/Async/Lanes.h"

#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/**
 * @brief Finds the DynDOLOD tree LOD shapes and builds their bend data: the trees a shape holds, and which vertices are whose.
 *
 * Object LOD merges many trees into one shape with no per-tree origin, so the trees come from
 * the CPU copy of the vertices: trunk cards give each tree's base and top, and each crown vertex
 * takes the nearest trunk card of its LOD block. Billboard-only shapes bend each card or piece
 * from its own foot. Builds run on one worker thread, so new LOD blocks do not stall the frame.
 * The vertex shader works the bend out from the vertex's position and its tree (TreeWind.hlsli, GetBendData).
 *
 * Tree-mod support covers 3D LOD built differently from DynDOLOD's own models (Happy Little Trees,
 * Nature of the Wild Lands, Ulvenwald, Enhanced Vanilla Trees): trunk cards mixed with 3D trunks and
 * stumps in one shape, and crowns without rim or soft lighting.
 *
 * In the LOD4 ring a 3D crown is many small leaf pieces, so the pieces whose boxes overlap are grouped
 * into one tree that bends as a whole: from its trunk card when it has one, otherwise from its ground,
 * the foot of the 3D trunk below it. The merge cuts such trunks into short pieces (segments); each
 * segment bends with the tree above it.
 *
 * The classification and the build read plain values, not engine objects, so Drawcall Limit Fix can run
 * them from its own records and vertex copies. BendWeights is the engine draws' cache of D3D11 buffers.
 */
namespace TreeShapes
{
	enum class Kind
	{
		None,
		Crown,
		Trunk
	};

	/** @brief What the classification reads of a shape and its Lighting property. */
	struct ShapeFacts
	{
		std::uint64_t propertyFlags = 0;  // BSShaderProperty::EShaderPropertyFlag bits
		bool subIndex = false;            // a BSSubIndexTriShape: DynDOLOD's merged object LOD
		bool triShape = false;            // a BSTriShape or one of its subclasses
		bool treeName = false;            // named 'treepassthru'
		std::uint32_t vertexCount = 0, triangleCount = 0;
		float worldScale = 1.0f;
	};

	/** @brief Classifies a shape by its shader flags, geometry type, shape name and layout. */
	Kind Classify(const ShapeFacts& a_shape, bool a_treeModSupport);

	/** @brief Classifies a Lighting or Utility pass. */
	Kind Classify(const RE::BSRenderPass* a_pass, bool a_treeModSupport);

	/** @brief DynDOLOD names the tree LOD shape of an object LOD block 'treepassthru', whatever billboard type made it. */
	bool IsTreeShapeName(const char* a_name);

	/** @brief A block's key from its world translate, which every shape of one LOD block shares. */
	std::uint64_t BlockKey(float a_x, float a_y);

	struct TrunkCard
	{
		float x, y, base, top;
		float random = 0.0f;  // timing offset and flutter choice, shared by a tree's crossed cards
		float scale = 1.0f;   // sway scale from the tree height
	};

	/** @brief A 3D crown, grouped from its leaf pieces, that trunk segments of other shapes join. */
	struct CrownTree
	{
		float x, y, radius, crownBase, top;
	};

	/** @brief A short, narrow piece of a mixed trunk shape: part of a 3D trunk the merge cut into pieces. */
	struct Segment
	{
		float x, y, base, top;
	};

	/** @brief The trunk cards, grouped crowns and trunk segments of one LOD block, which its shapes follow. */
	struct Block
	{
		std::vector<TrunkCard> cards;
		std::unordered_map<int64_t, std::vector<int>> grid;  // cell -> card indices
		std::unordered_set<const void*> trunkShapes;
		std::vector<CrownTree> trees;
		std::unordered_map<int64_t, std::vector<int>> treeGrid;  // cell -> tree indices
		std::unordered_set<const void*> crownShapes;             // the shapes whose trees are in trees
		std::vector<Segment> segments;
		std::unordered_map<int64_t, std::vector<int>> segmentGrid;  // cell -> segment indices
		uint32_t generation = 0;                                    // bumped when cards, trees or segments are added, so shapes that follow them rebuild
	};

	/** @brief A shape's CPU copy: float3 positions at offset 0 of each vertex, and its 16-bit triangle list if it has one. */
	struct ShapeData
	{
		const std::uint8_t* positions = nullptr;
		std::uint32_t stride = 0;
		std::uint32_t vertexCount = 0;
		const std::uint16_t* indices = nullptr;
		std::uint32_t triangleCount = 0;
		float worldScale = 1.0f;
		bool treeName = false;
	};

	/**
	 * @brief A shape's bend data as the vertex shader reads it, in rows of four words (TreeWind.hlsli, GetBendData).
	 *
	 * First one row per 64 vertices: for each 32 of them, the row of the tree the vertex before them belongs to, and a bit per
	 * vertex that starts another tree. Then one row per tree section: the trunk's x and y as halves; the foot's height; one over
	 * the tree's height and its sway scale as halves; its random as unorm16 and its radial as a half. Without a height the foot's
	 * word is the bend itself. A negative radial is the factor on the vertex's distance from the trunk.
	 */
	using BendRows = std::vector<std::uint32_t>;

	/**
	 * @brief What building a shape again needs of it, so the vertices need not be kept. A large scene has millions of units, so they are packed.
	 * A crown follows its block's trunk cards (Rebuild::Cards), a LOD4 crown grouped into whole trees also its segments (Rebuild::Trees),
	 * and a trunk shape with segments the trees its segments join (Rebuild::Segments).
	 */
	struct CrownUnits
	{
		/** @brief A part of a shape that bends as one: its vertices from first up to the next unit's, and its centre in steps from the shape's corner. */
		struct Unit
		{
			std::uint16_t first = 0, x = 0, y = 0;
		};
		struct Extent
		{
			float base = 0.0f, top = 0.0f;
		};
		enum class Rebuild : std::uint8_t
		{
			Cards,
			Trees,
			Segments,
		};
		static constexpr std::uint32_t kNone = UINT32_MAX;

		std::vector<Unit> units;      // in vertex order
		std::vector<Extent> extents;  // per unit: Cards only in the far rings, where a unit without a card bends from its own foot; Trees, a piece's;
		                              // Segments, a segment's
		std::vector<std::uint32_t> refs;                  // Trees and Segments, per unit: its tree in trees, or its section in fixed; kNone for a
		                                                  // piece too wide to be one tree, or for a segment
		std::vector<CrownTree> trees;                     // Trees: the shape's trees
		std::vector<std::array<std::uint32_t, 4>> fixed;  // Segments: the rows (BendRows) of the cards, trunks and still parts
		float cornerX = 0.0f, cornerY = 0.0f, step = 1.0f;
		std::uint32_t vertexCount = 0;
		float worldScale = 1.0f;
		bool treeMod = false;  // Cards: each unit is a connected piece of a tree mod's crown, else a vertex
		Rebuild rebuild = Rebuild::Cards;

		float X(const Unit& a_unit) const { return cornerX + a_unit.x * step; }
		float Y(const Unit& a_unit) const { return cornerY + a_unit.y * step; }
		/** @brief Whether the shape is built again when its block gains cards, trees or segments, and not only while it waits for its first cards. */
		bool FollowsBlock() const { return treeMod || rebuild != Rebuild::Cards; }
		std::size_t Bytes() const
		{
			return units.capacity() * sizeof(Unit) + extents.capacity() * sizeof(Extent) + refs.capacity() * sizeof(std::uint32_t) +
			       trees.capacity() * sizeof(CrownTree) + fixed.capacity() * sizeof(fixed[0]);
		}
	};

	enum class Built
	{
		Data,     // the output holds the shape's rows
		Still,    // nothing in the shape sways
		Waiting,  // a crown whose block has no trunk cards yet
	};

	/**
	 * @brief Builds a shape's bend data. A trunk adds its cards and segments to a_block once per a_shapeKey, and a LOD4 crown its
	 * trees, so the shapes that follow them are built again (BuildCrown) when the block gains more. a_units is left empty unless
	 * the shape is one of those.
	 */
	Built BuildBendData(Block& a_block, const void* a_shapeKey, const ShapeData& a_shape, Kind a_kind, bool a_treeModSupport, BendRows& a_out, CrownUnits& a_units);

	/** @brief Builds a shape's bend data again from its units and its block's cards, trees and segments. */
	Built BuildCrown(const Block& a_block, const CrownUnits& a_units, BendRows& a_out);

	/** @brief The engine draws' cache of D3D11 bend-data buffers, built on one worker thread. */
	class BendWeights
	{
	public:
		BendWeights() = default;
		BendWeights(const BendWeights&) = delete;
		BendWeights& operator=(const BendWeights&) = delete;
		~BendWeights();

		/**
		 * @brief Returns the bend data for a shape; a new shape is queued for the build thread.
		 * @return nullptr while its first build runs, or when the shape has nothing to sway or its block's trunks have not been drawn yet.
		 */
		ID3D11ShaderResourceView* Get(RE::BSGeometry* a_geometry, Kind a_kind, bool a_treeModSupport);

		/** @brief Takes over the finished builds, once per frame. */
		void Commit();

		/** @brief Frees the bend data of shapes not drawn for a while, and the blocks left without shapes. */
		void Evict();

		/** @brief Frees all bend data, so it is rebuilt with new settings. */
		void Clear();

		size_t Count() const
		{
			// Shapes still waiting for their first build have no data yet
			return static_cast<size_t>(std::ranges::count_if(entries, [](const auto& a_entry) { return static_cast<bool>(a_entry.second.srv); }));
		}

	private:
		/** @brief A shape copied off the render thread for its build. */
		struct Job
		{
			uint64_t id = 0;
			uint32_t epoch = 0;
			const void* vertexBuffer = nullptr;
			uint64_t blockKey = 0;
			Kind kind = Kind::None;
			bool treeModSupport = false;
			bool treeName = false;
			float worldScale = 1.0f;
			uint32_t triangleCount = 0;  // the shape's, which says whether it is all quads even without an index copy
			std::vector<RE::NiPoint3> positions;
			std::vector<uint16_t> indices;  // empty without a CPU index copy
		};

		struct Result
		{
			uint64_t id = 0;
			uint32_t epoch = 0;
			const void* vertexBuffer = nullptr;
			uint64_t blockKey = 0;
			uint32_t generation = 0;  // the block's generation after this build
			bool followsCards = false;
			bool gpuFailed = false;  // the buffer or its view could not be created
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
		};

		struct Entry
		{
			winrt::com_ptr<ID3D11ShaderResourceView> srv;  // nullptr while building, or for a shape left still
			uint32_t vertexCount = 0;
			float firstVertex[3]{};
			float lastSeen = 0.0f;  // seconds (NowSeconds)
			uint64_t blockKey = 0;
			uint64_t pendingJob = 0;  // the build in flight, 0 for none
			float retryAt = 0.0f;     // seconds (NowSeconds); after a failed buffer creation, 0 for none
			uint32_t generation = 0;
			bool followsCards = false;  // built again when its block gains trunk cards, trees or segments
		};

		/** @brief Queues a shape's build, with its positions already copied. @return the job id. */
		uint64_t Queue(uint64_t a_blockKey, const void* a_vertexBuffer, const ShapeData& a_shape, std::vector<RE::NiPoint3>&& a_positions, Kind a_kind, bool a_treeModSupport);

		/** @brief Builds a shape's bend data (BuildBendData) and buffer. Build thread only. */
		Result Build(const Job& a_job);

		std::unordered_map<uint64_t, Block> blocks;  // build thread only; key = the block's world translate

		std::unordered_map<const void*, Entry> entries;           // key = the shape's vertex buffer
		std::unordered_map<uint64_t, uint32_t> blockGenerations;  // the latest generation each block reported
		uint64_t nextJob = 1;
		uint32_t epoch = 0;  // bumped by Clear, so builds already queued are dropped

		std::mutex resultsMutex;
		std::vector<Result> results;

		/** @brief The build lane: one job at a time, in post order, so blocks has one user. */
		using BuildLane = RenderGraph::Frame::JobLane<std::function<void()>>;
		/** @brief Makes the lane on first use. */
		BuildLane& Builder();

		// Declared last, so it finishes its queue before the members it touches are destroyed
		std::unique_ptr<BuildLane> builder;
	};
}
