#pragma once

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
 *
 * Tree-mod support covers 3D LOD built differently from DynDOLOD's own models (Happy Little Trees,
 * Nature of the Wild Lands, Ulvenwald, Enhanced Vanilla Trees): trunk cards mixed with 3D trunks and
 * stumps in one shape, and crowns without rim or soft lighting.
 *
 * In the LOD4 ring a 3D crown is many small leaf pieces, so the pieces whose boxes overlap are grouped
 * into one tree that bends as a whole: from its trunk card when it has one, otherwise from its ground,
 * the foot of the 3D trunk below it. The merge cuts such trunks into short pieces (segments); each
 * segment bends with the tree above it.
 */
namespace TreeShapes
{
	enum class Kind
	{
		None,
		Crown,
		Trunk
	};

	struct ShapeFacts
	{
		std::uint64_t propertyFlags = 0;  // BSShaderProperty::EShaderPropertyFlag bits
		bool subIndex = false;            // a BSSubIndexTriShape: DynDOLOD's merged object LOD
		bool triShape = false;
		bool treeName = false;  // named 'treepassthru'
		std::uint32_t vertexCount = 0, triangleCount = 0;
		float worldScale = 1.0f;
	};

	Kind Classify(const ShapeFacts& a_shape, bool a_treeModSupport);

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

	/** @brief A 3D crown grouped from its leaf pieces. Trunk segments of other shapes join it. */
	struct CrownTree
	{
		float x, y, radius, crownBase, top;
	};

	/** @brief A short, narrow piece of a mixed trunk shape: part of a 3D trunk the merge cut into pieces. */
	struct Segment
	{
		float x, y, base, top;
	};

	struct Block
	{
		std::vector<TrunkCard> cards;
		std::unordered_map<int64_t, std::vector<int>> grid;
		std::unordered_set<const void*> trunkShapes;
		std::vector<CrownTree> trees;
		std::unordered_map<int64_t, std::vector<int>> treeGrid;
		std::unordered_set<const void*> crownShapes;  // the shapes whose trees are in trees
		std::vector<Segment> segments;
		std::unordered_map<int64_t, std::vector<int>> segmentGrid;
		uint32_t generation = 0;  // bumped when any are added, so shapes that follow them rebuild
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
	 * @brief A shape's bend data in rows of four words (TreeWind.hlsli, GetBendData).
	 *
	 * First one row per 64 vertices: for each 32 of them, the row of the tree the vertex before them belongs to, and a bit per vertex that
	 * starts another tree. Then one row per tree section: the trunk's x and y (halves), the foot's height, one over the tree's height and its
	 * sway scale (halves), its random (unorm16) and its radial (half). Without a height the foot's word is the bend itself. A negative radial
	 * is the factor on the vertex's distance from the trunk.
	 */
	using BendRows = std::vector<std::uint32_t>;

	/**
	 * @brief What building a shape again needs, instead of its vertices. Packed, since a large scene has millions of units. A
	 * crown follows its block's trunk cards, a grouped LOD4 crown also its segments, and a trunk with segments the trees they join.
	 */
	struct CrownUnits
	{
		/** @brief A part that bends as one: vertices from first up to the next unit's, and its centre in steps from the shape's corner. */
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

		std::vector<Unit> units;                          // in vertex order
		std::vector<Extent> extents;                      // per unit: Cards only in the far rings, where a unit without a card bends from its own foot; Trees, a piece's;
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
		/** @brief Whether the shape is built again whenever its block gains cards, trees or segments. */
		bool FollowsBlock() const { return treeMod || rebuild != Rebuild::Cards; }
		std::size_t Bytes() const
		{
			return units.capacity() * sizeof(Unit) + extents.capacity() * sizeof(Extent) + refs.capacity() * sizeof(std::uint32_t) +
			       trees.capacity() * sizeof(CrownTree) + fixed.capacity() * sizeof(fixed[0]);
		}
	};

	enum class Built
	{
		Data,
		Still,    // nothing in the shape sways
		Waiting,  // a crown whose block has no trunk cards yet
	};

	/**
	 * @brief Builds a shape's bend data. A trunk adds its cards and segments to a_block once per a_shapeKey, and a LOD4 crown its trees.
	 * a_units is filled only for shapes that follow their block (BuildCrown).
	 */
	Built BuildBendData(Block& a_block, const void* a_shapeKey, const ShapeData& a_shape, Kind a_kind, bool a_treeModSupport, BendRows& a_out, CrownUnits& a_units);

	Built BuildCrown(const Block& a_block, const CrownUnits& a_units, BendRows& a_out);
}
