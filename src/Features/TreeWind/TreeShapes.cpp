#include "TreeShapes.h"

#include <DirectXPackedVector.h>
#include <array>
#include <bit>
#include <cfloat>
#include <chrono>
#include <numeric>

#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"

namespace TreeShapes
{
	namespace
	{
		// A tall LOD pine in world units sways at scale 1
		constexpr float kReferenceTreeHeight = 1600.0f;
		// Crown vertices sit within this many model units (at LOD4 scale) of their trunk
		constexpr float kCrownRadius = 100.0f;
		constexpr float kCellSize = 128.0f;
		// Shapes at this world scale and above are in the LOD8 and LOD16 rings
		constexpr float kFarRingScale = 6.0f;
		// Neighbouring trunk-card quads pair up when their centres are closer than this, in model units
		constexpr float kPairDistance = 8.0f;
		// Bend data of a shape not drawn for this many game seconds is freed
		constexpr float kEvictSeconds = 60.0f;
		// A build whose buffer could not be created is retried after this many game seconds
		constexpr float kRetrySeconds = 5.0f;
		// Leaf pieces are grouped through a grid of the cells their boxes cover; a cell is as wide as most pieces
		// (the 90th percentile), but at least this share of the crown radius
		constexpr float kGroupCell = 0.16f;
		// A group wider than this many crown radii spans several trees; its pieces then bend one by one
		constexpr float kMaxTreeWidth = 2.5f;
		// A trunk segment is narrower than this share of the crown radius
		constexpr float kSegmentWidth = 0.35f;
		// A segment belongs to a tree when its centre lies within this share of the crown radius of the tree's
		// centre, or within kSegmentShare of the tree's own radius if that is more
		constexpr float kSegmentReach = 0.25f;
		constexpr float kSegmentShare = 0.6f;

		bool IsAllQuads(std::uint32_t a_vertexCount, std::uint32_t a_triangleCount)
		{
			return a_triangleCount > 0 && a_vertexCount == 2u * a_triangleCount;
		}

		// Sway scale from the tree height: the offset is in model units, so LOD8 and LOD16 shapes are scaled back to LOD4
		float TreeScale(float a_heightModel, float a_worldScale, float a_random)
		{
			const float worldScale = std::max(a_worldScale, 0.01f);
			return std::clamp(a_heightModel * worldScale / kReferenceTreeHeight, 0.25f, 1.25f) * (0.8f + 0.4f * a_random) * (4.0f / worldScale);
		}

		float Hash01(float a_x, float a_y)
		{
			uint32_t h = static_cast<uint32_t>(static_cast<int32_t>(std::floor(a_x))) * 73856093u ^
			             static_cast<uint32_t>(static_cast<int32_t>(std::floor(a_y))) * 19349663u;
			h ^= h >> 13;
			h *= 0x5bd1e995u;
			h ^= h >> 15;
			return static_cast<float>(h & 0xFFFFFF) / static_cast<float>(0xFFFFFF);
		}

		int64_t CellKey(int a_cx, int a_cy)
		{
			return (static_cast<int64_t>(a_cx) << 32) ^ static_cast<uint32_t>(a_cy);
		}

		int CellOf(float a_value)
		{
			return static_cast<int>(std::floor(a_value / kCellSize));
		}

		// Seconds on a steady clock for eviction and retries. ORG's State has no game timer; a steady clock keeps the spacing.
		float NowSeconds()
		{
			static const auto start = std::chrono::steady_clock::now();
			return std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
		}

		int PairCellOf(float a_value)
		{
			return static_cast<int>(std::floor(a_value / kPairDistance));
		}

		struct VertexView
		{
			const uint8_t* raw = nullptr;
			uint32_t stride = 0;
			uint32_t count = 0;

			RE::NiPoint3 operator()(uint32_t a_index) const
			{
				const auto* f = reinterpret_cast<const float*>(raw + static_cast<size_t>(a_index) * stride);
				return { f[0], f[1], f[2] };
			}
		};

		// The build thread works on its own copy: the engine frees its CPU copies when the shape unloads
		std::vector<RE::NiPoint3> CopyPositions(const VertexView& a_vertices)
		{
			std::vector<RE::NiPoint3> positions(a_vertices.count);
			for (uint32_t i = 0; i < a_vertices.count; ++i)
				positions[i] = a_vertices(i);
			return positions;
		}

		// The engine draw's CPU copy of a shape, keyed by its vertex buffer
		bool GetShapeData(RE::BSGeometry* a_geometry, ShapeData& a_out, const void*& a_vertexBuffer)
		{
			auto rendererData = a_geometry->GetGeometryRuntimeData().rendererData;
			auto triShape = a_geometry->AsTriShape();
			if (!rendererData || !rendererData->rawVertexData || !rendererData->vertexBuffer || !triShape)
				return false;

			// Positions must be full-precision float4 at offset 0
			auto& desc = rendererData->vertexDesc;
			const uint32_t stride = desc.GetSize();
			if (stride < 16 || desc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_TEXCOORD0) != 16)
				return false;

			const auto& shape = triShape->GetTrishapeRuntimeData();
			a_out.positions = reinterpret_cast<const std::uint8_t*>(rendererData->rawVertexData);
			a_out.stride = stride;
			a_out.vertexCount = shape.vertexCount;
			a_out.indices = reinterpret_cast<const std::uint16_t*>(rendererData->rawIndexData);
			a_out.triangleCount = shape.triangleCount;
			a_out.worldScale = a_geometry->world.scale;
			a_out.treeName = IsTreeShapeName(a_geometry->name.c_str());
			a_vertexBuffer = rendererData->vertexBuffer;
			return a_out.vertexCount > 0;
		}

		// Connected pieces of a shape from its CPU index copy: the root vertex of each vertex's piece.
		// Without an index copy every vertex is its own piece.
		std::vector<uint32_t> PieceRoots(const uint16_t* a_indices, uint32_t a_triangleCount, uint32_t a_vertexCount)
		{
			std::vector<uint32_t> parent(a_vertexCount);
			std::iota(parent.begin(), parent.end(), 0u);
			const auto find = [&](uint32_t a) {
				while (parent[a] != a) {
					parent[a] = parent[parent[a]];
					a = parent[a];
				}
				return a;
			};
			for (uint32_t t = 0; a_indices && t < a_triangleCount; ++t) {
				const uint32_t a = a_indices[t * 3], b = a_indices[t * 3 + 1], c = a_indices[t * 3 + 2];
				if (a >= a_vertexCount || b >= a_vertexCount || c >= a_vertexCount)
					continue;
				parent[find(b)] = find(a);
				parent[find(c)] = find(a);
			}
			for (uint32_t i = 0; i < a_vertexCount; ++i)
				parent[i] = find(i);
			return parent;
		}

		void AddCard(Block& a_block, TrunkCard a_card, float a_worldScale)
		{
			// Crossed card pairs of one tree share its random and scale
			const TrunkCard* twin = nullptr;
			if (const auto it = a_block.grid.find(CellKey(CellOf(a_card.x), CellOf(a_card.y))); it != a_block.grid.end()) {
				for (const int i : it->second) {
					const auto& other = a_block.cards[i];
					if ((other.x - a_card.x) * (other.x - a_card.x) + (other.y - a_card.y) * (other.y - a_card.y) < 64.0f) {
						twin = &other;
						break;
					}
				}
			}
			if (twin) {
				a_card.random = twin->random;
				a_card.scale = twin->scale;
			} else {
				a_card.random = Hash01(a_card.x, a_card.y);
				a_card.scale = TreeScale(a_card.top - a_card.base, a_worldScale, Hash01(a_card.y * 1.37f + 11.0f, a_card.x * 0.71f - 5.0f));
			}
			a_block.grid[CellKey(CellOf(a_card.x), CellOf(a_card.y))].push_back(static_cast<int>(a_block.cards.size()));
			a_block.cards.push_back(a_card);
		}

		const TrunkCard* NearestCard(const Block& a_block, float a_x, float a_y)
		{
			const int cx = CellOf(a_x), cy = CellOf(a_y);
			const TrunkCard* best = nullptr;
			float bestDistance = FLT_MAX;
			for (int dy = -1; dy <= 1; ++dy) {
				for (int dx = -1; dx <= 1; ++dx) {
					const auto it = a_block.grid.find(CellKey(cx + dx, cy + dy));
					if (it == a_block.grid.end())
						continue;
					for (const int i : it->second) {
						const auto& card = a_block.cards[i];
						const float distance = (a_x - card.x) * (a_x - card.x) + (a_y - card.y) * (a_y - card.y);
						if (distance < bestDistance) {
							bestDistance = distance;
							best = &card;
						}
					}
				}
			}
			return best;
		}

		// Nearest card within a_maxDistance model units, or nullptr: a piece far from any trunk card stays still
		const TrunkCard* NearestCardWithin(const Block& a_block, float a_x, float a_y, float a_maxDistance)
		{
			const int cx = CellOf(a_x), cy = CellOf(a_y);
			const int reach = static_cast<int>(std::ceil(a_maxDistance / kCellSize));
			const TrunkCard* best = nullptr;
			float bestDistance = a_maxDistance * a_maxDistance;
			for (int dy = -reach; dy <= reach; ++dy) {
				for (int dx = -reach; dx <= reach; ++dx) {
					const auto it = a_block.grid.find(CellKey(cx + dx, cy + dy));
					if (it == a_block.grid.end())
						continue;
					for (const int i : it->second) {
						const auto& card = a_block.cards[i];
						const float distance = (a_x - card.x) * (a_x - card.x) + (a_y - card.y) * (a_y - card.y);
						if (distance < bestDistance) {
							bestDistance = distance;
							best = &card;
						}
					}
				}
			}
			return best;
		}

		// Is a_vertices[a_first .. a_first + 3] a trunk card? Two corners at the bottom and two at the top, the top
		// centred over the bottom and no wider, taller than wide. Used where tree mods merge the cards with 3D trunks
		// and stumps into one shape, so the shape is not all quads.
		bool IsCardQuad(const VertexView& a_vertices, uint32_t a_first)
		{
			RE::NiPoint3 p[4];
			for (uint32_t k = 0; k < 4; ++k)
				p[k] = a_vertices(a_first + k);
			// Trees are placed tilted by up to ~11 degrees, so sort by height: the two lowest corners are the bottom
			std::sort(std::begin(p), std::end(p), [](const RE::NiPoint3& a, const RE::NiPoint3& b) { return a.z < b.z; });
			const RE::NiPoint3* low = p;
			const RE::NiPoint3* high = p + 2;
			const float height = (high[0].z + high[1].z - low[0].z - low[1].z) * 0.5f;
			if (height < 32.0f || low[1].z - low[0].z > 0.1f * height || high[1].z - high[0].z > 0.1f * height)
				return false;
			const float widthLow = std::hypot(low[0].x - low[1].x, low[0].y - low[1].y);
			const float widthHigh = std::hypot(high[0].x - high[1].x, high[0].y - high[1].y);
			const float offsetX = (low[0].x + low[1].x - high[0].x - high[1].x) * 0.5f;
			const float offsetY = (low[0].y + low[1].y - high[0].y - high[1].y) * 0.5f;
			return widthLow > 0.5f && widthLow < height && widthHigh <= widthLow * 1.5f + 1.0f && std::hypot(offsetX, offsetY) < 0.25f * height + 1.0f;
		}

		/** @brief A section's row (BendRows). Sections that bend alike compare equal, so neighbours merge. */
		using Section = std::array<std::uint32_t, 4>;

		std::uint32_t Halves(float a_low, float a_high)
		{
			using DirectX::PackedVector::XMConvertFloatToHalf;
			return XMConvertFloatToHalf(a_low) | (static_cast<std::uint32_t>(XMConvertFloatToHalf(a_high)) << 16);
		}

		std::uint32_t RandomAndRadial(float a_random, float a_radial)
		{
			return static_cast<std::uint32_t>(std::lround(std::clamp(a_random, 0.0f, 1.0f) * 65535.0f)) | Halves(0.0f, a_radial);
		}

		// Sway scale 0, for the vertices no tree takes.
		constexpr Section kStill{};

		/** @brief Bends from a_base to a_top, every vertex at the same a_radial from the trunk. */
		Section FootSection(float a_base, float a_top, float a_random, float a_scale, float a_radial)
		{
			return { 0u, std::bit_cast<std::uint32_t>(a_base), Halves(1.0f / std::max(a_top - a_base, 1.0f), a_scale), RandomAndRadial(a_random, a_radial) };
		}

		/** @brief Bends by a_bend everywhere. */
		Section EvenSection(float a_bend, float a_random, float a_scale, float a_radial)
		{
			return { 0u, std::bit_cast<std::uint32_t>(a_bend), Halves(0.0f, a_scale), RandomAndRadial(a_random, a_radial) };
		}

		/** @brief Follows a_card, flapping more the further a vertex is from it, up to a_crownRadius. */
		Section CardSection(const TrunkCard& a_card, float a_crownRadius)
		{
			auto section = FootSection(a_card.base, a_card.top, a_card.random, a_card.scale, -1.0f / a_crownRadius);
			section[0] = Halves(a_card.x, a_card.y);
			return section;
		}

		/** @brief Collects a shape's sections in vertex order and lays the rows out. */
		class SectionWriter
		{
		public:
			/** @brief The vertices from a_first up to the next call's are a_section's. The first call's a_first is 0. */
			void Add(std::uint32_t a_first, const Section& a_section)
			{
				if (!sections.empty() && sections.back() == a_section)
					return;
				firsts.push_back(a_first);
				sections.push_back(a_section);
			}

			void Write(std::uint32_t a_vertexCount, BendRows& a_out) const
			{
				const std::uint32_t startRows = (a_vertexCount + 63) / 64;
				a_out.assign((std::size_t(startRows) + sections.size()) * 4, 0u);
				std::uint32_t row = startRows - 1;
				std::size_t next = 0;
				for (std::uint32_t group = 0; group < startRows * 2; ++group) {
					std::uint32_t starts = 0;
					a_out[group * 2] = row;
					for (; next < firsts.size() && firsts[next] < (group + 1) * 32; ++next)
						starts |= 1u << (firsts[next] & 31);
					a_out[group * 2 + 1] = starts;
					row += std::popcount(starts);
				}
				std::memcpy(a_out.data() + std::size_t(startRows) * 4, sections.data(), sections.size() * sizeof(Section));
			}

		private:
			std::vector<std::uint32_t> firsts;
			std::vector<Section> sections;
		};

		float CrownRadius(float a_worldScale)
		{
			return kCrownRadius * 4.0f / std::max(a_worldScale, 0.01f);
		}

		// The random and sway scale of a tree from its centre and height: the parts of one tree share its rounded centre
		float TreeRandom(float a_x, float a_y)
		{
			return Hash01(std::round(a_x / 8.0f), std::round(a_y / 8.0f));
		}

		float TreeScaleAt(float a_x, float a_y, float a_height, float a_worldScale)
		{
			const float rx = std::round(a_x / 8.0f), ry = std::round(a_y / 8.0f);
			return TreeScale(std::max(a_height, 1.0f), a_worldScale, Hash01(ry * 1.37f + 11.0f, rx * 0.71f - 5.0f));
		}

		/** @brief A card or piece that is its own tree: it bends from its own foot. */
		Section OwnFootSection(float a_x, float a_y, float a_base, float a_top, float a_worldScale)
		{
			return FootSection(a_base, a_top, TreeRandom(a_x, a_y), TreeScaleAt(a_x, a_y, a_top - a_base, a_worldScale), 0.6f);
		}

		// Calls a_visit(index) for every entry of a grid of kCellSize cells within a_reach of (a_x, a_y)
		template <class Visit>
		void ForCells(const std::unordered_map<int64_t, std::vector<int>>& a_grid, float a_x, float a_y, float a_reach, Visit&& a_visit)
		{
			const int x0 = CellOf(a_x - a_reach), x1 = CellOf(a_x + a_reach);
			const int y0 = CellOf(a_y - a_reach), y1 = CellOf(a_y + a_reach);
			for (int cy = y0; cy <= y1; ++cy) {
				for (int cx = x0; cx <= x1; ++cx) {
					const auto it = a_grid.find(CellKey(cx, cy));
					if (it == a_grid.end())
						continue;
					for (const int i : it->second)
						a_visit(i);
				}
			}
		}

		float SegmentReach(float a_treeRadius, float a_crownRadius)
		{
			return std::max(kSegmentReach * a_crownRadius, kSegmentShare * a_treeRadius);
		}

		// Does the segment belong to the tree: under its centre and starting below its top
		bool SegmentOfTree(const Segment& a_segment, const CrownTree& a_tree, float a_crownRadius)
		{
			const float reach = SegmentReach(a_tree.radius, a_crownRadius);
			return a_segment.base < a_tree.top && (a_segment.x - a_tree.x) * (a_segment.x - a_tree.x) + (a_segment.y - a_tree.y) * (a_segment.y - a_tree.y) < reach * reach;
		}

		// The tree's ground: the foot of the lowest segment under it, or the bottom of its crown
		float TreeGround(const Block& a_block, const CrownTree& a_tree, float a_crownRadius)
		{
			float ground = a_tree.crownBase;
			ForCells(a_block.segmentGrid, a_tree.x, a_tree.y, SegmentReach(a_tree.radius, a_crownRadius), [&](int a_index) {
				const auto& segment = a_block.segments[a_index];
				if (SegmentOfTree(segment, a_tree, a_crownRadius))
					ground = std::min(ground, segment.base);
			});
			return ground;
		}

		// The tree a segment belongs to, or null: the nearest whose reach holds it
		const CrownTree* TreeOfSegment(const Block& a_block, const Segment& a_segment, float a_crownRadius)
		{
			const CrownTree* best = nullptr;
			float bestDistance = FLT_MAX;
			// A tree's reach is at most kSegmentShare of half the widest tree group
			ForCells(a_block.treeGrid, a_segment.x, a_segment.y, std::max(kSegmentReach, kSegmentShare * 0.5f * kMaxTreeWidth) * a_crownRadius, [&](int a_index) {
				const auto& tree = a_block.trees[a_index];
				const float distance = (a_segment.x - tree.x) * (a_segment.x - tree.x) + (a_segment.y - tree.y) * (a_segment.y - tree.y);
				if (distance < bestDistance && SegmentOfTree(a_segment, tree, a_crownRadius)) {
					bestDistance = distance;
					best = &tree;
				}
			});
			return best;
		}

		/**
		* @brief How a whole tree bends, for its crown (a_radial) and the segments of its trunk (0): from the trunk card under its
		* crown when it has one, otherwise from its ground. Cards and segments are only ever added, so the result settles once
		* the block's trunk shapes are in.
		*/
		Section TreeSection(const Block& a_block, const CrownTree& a_tree, float a_crownRadius, float a_worldScale, float a_radial)
		{
			Section section;
			if (const auto* card = NearestCardWithin(a_block, a_tree.x, a_tree.y, std::clamp(a_tree.radius, 0.3f * a_crownRadius, 1.2f * a_crownRadius)))
				section = FootSection(card->base, card->top, card->random, card->scale, a_radial);
			else {
				const float ground = TreeGround(a_block, a_tree, a_crownRadius);
				section = FootSection(ground, a_tree.top, TreeRandom(a_tree.x, a_tree.y), TreeScaleAt(a_tree.x, a_tree.y, a_tree.top - ground, a_worldScale), a_radial);
			}
			// The crown flaps more the further a vertex is from the tree's centre
			if (a_radial < 0.0f)
				section[0] = Halves(a_tree.x, a_tree.y);
			return section;
		}

		/** @brief A trunk segment bends with its tree, or stays still without one. */
		Section SegmentSection(const Block& a_block, const Segment& a_segment, float a_crownRadius, float a_worldScale)
		{
			const auto* tree = TreeOfSegment(a_block, a_segment, a_crownRadius);
			return tree ? TreeSection(a_block, *tree, a_crownRadius, a_worldScale, 0.0f) : kStill;
		}

		/** @brief Sets a_units' corner and step over a_vertices, for Unit. */
		template <class Vertices>
		void PlaceUnits(CrownUnits& a_units, const Vertices& a_vertices, float a_worldScale)
		{
			float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
			for (uint32_t i = 0; i < a_vertices.count; ++i) {
				const auto p = a_vertices(i);
				minX = std::min(minX, p.x);
				maxX = std::max(maxX, p.x);
				minY = std::min(minY, p.y);
				maxY = std::max(maxY, p.y);
			}
			a_units.vertexCount = a_vertices.count;
			a_units.worldScale = a_worldScale;
			a_units.cornerX = minX;
			a_units.cornerY = minY;
			a_units.step = std::max({ maxX - minX, maxY - minY, 1.0f }) / 65535.0f;
		}

		/** @brief A unit from a_first at (a_x, a_y), in a_units' steps. */
		CrownUnits::Unit UnitAt(const CrownUnits& a_units, uint32_t a_first, float a_x, float a_y)
		{
			const auto steps = [&](float a_distance) { return static_cast<std::uint16_t>(std::clamp(std::round(a_distance / a_units.step), 0.0f, 65535.0f)); };
			return { static_cast<std::uint16_t>(a_first), steps(a_x - a_units.cornerX), steps(a_y - a_units.cornerY) };
		}

		/** @brief The extent of a connected piece. */
		struct Piece
		{
			float sumX = 0.0f, sumY = 0.0f, minX = FLT_MAX, maxX = -FLT_MAX, minY = FLT_MAX, maxY = -FLT_MAX, minZ = FLT_MAX, maxZ = -FLT_MAX;
			int count = 0;

			void Add(const RE::NiPoint3& a_point)
			{
				sumX += a_point.x;
				sumY += a_point.y;
				minX = std::min(minX, a_point.x);
				maxX = std::max(maxX, a_point.x);
				minY = std::min(minY, a_point.y);
				maxY = std::max(maxY, a_point.y);
				minZ = std::min(minZ, a_point.z);
				maxZ = std::max(maxZ, a_point.z);
				++count;
			}
			void Merge(const Piece& a_piece)
			{
				sumX += a_piece.sumX;
				sumY += a_piece.sumY;
				minX = std::min(minX, a_piece.minX);
				maxX = std::max(maxX, a_piece.maxX);
				minY = std::min(minY, a_piece.minY);
				maxY = std::max(maxY, a_piece.maxY);
				minZ = std::min(minZ, a_piece.minZ);
				maxZ = std::max(maxZ, a_piece.maxZ);
				count += a_piece.count;
			}
			float X() const { return sumX / count; }
			float Y() const { return sumY / count; }
			float Width() const { return std::max(maxX - minX, maxY - minY); }
		};

		struct QuadBounds
		{
			float base = FLT_MAX, top = -FLT_MAX, cx = 0.0f, cy = 0.0f;
		};

		QuadBounds GetQuadBounds(const VertexView& a_vertices, uint32_t a_first)
		{
			QuadBounds q;
			for (uint32_t k = 0; k < 4; ++k) {
				const auto p = a_vertices(a_first + k);
				q.base = std::min(q.base, p.z);
				q.top = std::max(q.top, p.z);
				q.cx += p.x * 0.25f;
				q.cy += p.y * 0.25f;
			}
			return q;
		}
	}

	bool IsTreeShapeName(const char* a_name)
	{
		return a_name && std::strcmp(a_name, "treepassthru") == 0;
	}

	std::uint64_t BlockKey(float a_x, float a_y)
	{
		const auto x = static_cast<int32_t>(a_x);
		const auto y = static_cast<int32_t>(a_y);
		return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(y);
	}

	Kind Classify(const ShapeFacts& a_shape, bool a_treeModSupport)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		const auto has = [&](Flag a_flag) { return (a_shape.propertyFlags & static_cast<std::uint64_t>(a_flag)) != 0; };
		if (!has(Flag::kVertexColors) || has(Flag::kLODObjects) || has(Flag::kHDLODObjects) || has(Flag::kTreeAnim) || has(Flag::kLODLandscape))
			return Kind::None;

		// DynDOLOD's merged object LOD geometry; loaded plants with the same flags are plain BSTriShapes
		if (!a_shape.subIndex)
			return Kind::None;

		if (a_shape.treeName)
			return Kind::Crown;

		// 3D LOD crowns
		if (has(Flag::kTwoSided) && (has(Flag::kRimLighting) || has(Flag::kSoftLighting)))
			return Kind::Crown;

		const bool allQuads = a_shape.triShape && IsAllQuads(a_shape.vertexCount, a_shape.triangleCount);
		if (!has(Flag::kTwoSided) && !has(Flag::kRimLighting) && !has(Flag::kSoftLighting)) {
			// 3D LOD trunks are flat crossed cards: quads only, which rocks and buildings with the same flags are not.
			// Tree mods merge the cards with 3D trunks and stumps; the bend data then looks for the cards.
			return allQuads || (a_treeModSupport && a_shape.triShape) ? Kind::Trunk : Kind::None;
		}

		// Tree-mod crowns: two-sided without rim or soft lighting, never all quads, and only in the LOD4 ring;
		// at LOD8 and LOD16 the tree-mod trees are billboards and these shapes are not trees
		if (a_treeModSupport && a_shape.triShape && !allQuads && has(Flag::kTwoSided) && a_shape.worldScale < kFarRingScale)
			return Kind::Crown;

		return Kind::None;
	}

	Kind Classify(const RE::BSRenderPass* a_pass, bool a_treeModSupport)
	{
		const auto property = a_pass ? a_pass->shaderProperty : nullptr;
		const auto geometry = a_pass ? a_pass->geometry : nullptr;
		if (!property || !geometry)
			return Kind::None;

		// Every Lighting and Utility draw comes here, so the rest is read only for sub-index shapes
		static REL::Relocation<const RE::NiRTTI*> subIndexTriShapeRTTI{ RE::BSSubIndexTriShape::Ni_RTTI };
		if (geometry->GetRTTI() != subIndexTriShapeRTTI.get())
			return Kind::None;

		ShapeFacts facts;
		facts.propertyFlags = property->flags.underlying();
		facts.subIndex = true;
		facts.treeName = IsTreeShapeName(geometry->name.c_str());
		facts.worldScale = geometry->world.scale;
		if (const auto triShape = geometry->AsTriShape()) {
			facts.triShape = true;
			facts.vertexCount = triShape->GetTrishapeRuntimeData().vertexCount;
			facts.triangleCount = triShape->GetTrishapeRuntimeData().triangleCount;
		}
		return Classify(facts, a_treeModSupport);
	}

	Built BuildBendData(Block& a_block, const void* a_shapeKey, const ShapeData& a_shape, Kind a_kind, bool a_treeModSupport, BendRows& a_out, CrownUnits& a_units)
	{
		a_units = {};
		const VertexView vertices{ a_shape.positions, a_shape.stride, a_shape.vertexCount };
		if (!vertices.raw || !vertices.count || a_kind == Kind::None)
			return Built::Still;
		auto& block = a_block;
		const float worldScale = a_shape.worldScale;
		const bool allQuads = IsAllQuads(a_shape.vertexCount, a_shape.triangleCount);
		const auto indices = a_shape.indices;
		const uint32_t triangleCount = a_shape.triangleCount;
		SectionWriter writer;

		if (a_kind == Kind::Trunk) {
			// First vertex of each trunk card
			std::vector<uint32_t> cardStarts;
			if (allQuads) {
				for (uint32_t c = 0; c + 3 < vertices.count; c += 4)
					cardStarts.push_back(c);
			} else {
				// Tree mods: find the cards among 3D trunks and stumps. A tree's cards cross at one centre, so a lone
				// tall quad (a pillar face, a post) without a partner is skipped.
				std::vector<uint32_t> candidates;
				for (uint32_t i = 0; i + 3 < vertices.count;) {
					if (IsCardQuad(vertices, i)) {
						candidates.push_back(i);
						i += 4;
					} else {
						++i;
					}
				}
				std::vector<QuadBounds> bounds;
				bounds.reserve(candidates.size());
				// Bucket the quad centres in kPairDistance cells: a partner closer than that lies in one of the 3x3 neighbouring cells
				std::unordered_map<int64_t, std::vector<size_t>> pairGrid;
				for (size_t a = 0; a < candidates.size(); ++a) {
					bounds.push_back(GetQuadBounds(vertices, candidates[a]));
					pairGrid[CellKey(PairCellOf(bounds[a].cx), PairCellOf(bounds[a].cy))].push_back(a);
				}
				for (size_t a = 0; a < candidates.size(); ++a) {
					const int px = PairCellOf(bounds[a].cx), py = PairCellOf(bounds[a].cy);
					bool paired = false;
					for (int dy = -1; dy <= 1 && !paired; ++dy) {
						for (int dx = -1; dx <= 1 && !paired; ++dx) {
							const auto it = pairGrid.find(CellKey(px + dx, py + dy));
							if (it == pairGrid.end())
								continue;
							for (const size_t b : it->second) {
								if (a != b && std::hypot(bounds[a].cx - bounds[b].cx, bounds[a].cy - bounds[b].cy) < kPairDistance) {
									paired = true;
									break;
								}
							}
						}
					}
					if (paired)
						cardStarts.push_back(candidates[a]);
				}
			}

			// Tree mods: trees with a real 3D trunk instead of cards. A tall, narrow piece of a mixed shape is such a
			// trunk: it registers as its tree's card, so the crown follows it, and bends from its foot.
			std::vector<TrunkCard> trunks;
			std::vector<uint32_t> roots;
			std::unordered_map<uint32_t, size_t> trunkOfPiece;
			std::vector<Segment> segments;
			std::unordered_map<uint32_t, size_t> segmentOfPiece;
			std::vector<bool> onCard(vertices.count, false);
			for (const auto c : cardStarts)
				for (uint32_t k = 0; k < 4; ++k)
					onCard[c + k] = true;
			if (!allQuads && indices) {
				const float crownRadius = CrownRadius(worldScale);
				roots = PieceRoots(indices, triangleCount, vertices.count);
				std::unordered_map<uint32_t, Piece> pieces;
				std::unordered_set<uint32_t> withCards;
				for (uint32_t i = 0; i < vertices.count; ++i) {
					pieces[roots[i]].Add(vertices(i));
					if (onCard[i])
						withCards.insert(roots[i]);
				}
				for (const auto& [root, piece] : pieces) {
					const float width = std::max(piece.maxX - piece.minX, piece.maxY - piece.minY);
					const float height = piece.maxZ - piece.minZ;
					if (!withCards.contains(root) && piece.count >= 6 && width < 0.6f * crownRadius && height > 64.0f && height > 3.0f * width) {
						trunkOfPiece[root] = trunks.size();
						trunks.push_back({ piece.X(), piece.Y(), piece.minZ, piece.maxZ });
					} else if (!withCards.contains(root) && worldScale < kFarRingScale && piece.count >= 3 && width < kSegmentWidth * crownRadius) {
						// Part of a 3D trunk the merge cut into short pieces, or a small object: it bends with the 3D crown
						// above it, if there is one
						segmentOfPiece[root] = segments.size();
						segments.push_back({ piece.X(), piece.Y(), piece.minZ, piece.maxZ });
					}
				}
			}

			// Each trunk registers its tree for the crowns of this block, and its segments for their trees, once per shape
			if (block.trunkShapes.insert(a_shapeKey).second && (!cardStarts.empty() || !trunks.empty() || !segments.empty())) {
				++block.generation;
				for (const auto& trunk : trunks)
					AddCard(block, trunk, worldScale);
				for (const auto c : cardStarts) {
					const auto q = GetQuadBounds(vertices, c);
					AddCard(block, { q.cx, q.cy, q.base, q.top }, worldScale);
				}
				for (const auto& segment : segments) {
					block.segmentGrid[CellKey(CellOf(segment.x), CellOf(segment.y))].push_back(static_cast<int>(block.segments.size()));
					block.segments.push_back(segment);
				}
			}
			if (cardStarts.empty() && trunks.empty() && segments.empty())
				return Built::Still;

			// Each card or trunk bends from its own foot, with its tree's random and scale
			const auto trunkSection = [&](float a_x, float a_y, float a_base, float a_top) {
				const auto* card = NearestCard(block, a_x, a_y);
				return FootSection(a_base, a_top, card ? card->random : 0.5f, card ? card->scale : 1.0f, 0.0f);
			};
			std::vector<Section> trunkSections;
			trunkSections.reserve(trunks.size());
			for (const auto& trunk : trunks)
				trunkSections.push_back(trunkSection(trunk.x, trunk.y, trunk.base, trunk.top));
			// Segments follow the trees of their block, so a shape with segments keeps units to be built again from
			if (!segments.empty()) {
				a_units.rebuild = CrownUnits::Rebuild::Segments;
				PlaceUnits(a_units, vertices, worldScale);
			}
			std::uint32_t lastSegment = CrownUnits::kNone;
			const auto add = [&](uint32_t a_first, const Section& a_section) {
				if (segments.empty()) {
					writer.Add(a_first, a_section);
					return;
				}
				lastSegment = CrownUnits::kNone;
				if (!a_units.refs.empty() && a_units.refs.back() != CrownUnits::kNone && a_units.fixed[a_units.refs.back()] == a_section)
					return;
				a_units.units.push_back(UnitAt(a_units, a_first, 0.0f, 0.0f));
				a_units.extents.push_back({});
				a_units.refs.push_back(static_cast<std::uint32_t>(a_units.fixed.size()));
				a_units.fixed.push_back(a_section);
			};
			for (uint32_t i = 0; i < vertices.count;) {
				// Only a card's first vertex is reached here with onCard set
				if (onCard[i]) {
					const auto q = GetQuadBounds(vertices, i);
					add(i, trunkSection(q.cx, q.cy, q.base, q.top));
					i += 4;
					continue;
				}
				if (const auto segment = segments.empty() ? segmentOfPiece.end() : segmentOfPiece.find(roots[i]); segment != segmentOfPiece.end()) {
					if (lastSegment != segment->second) {
						lastSegment = static_cast<std::uint32_t>(segment->second);
						const auto& data = segments[segment->second];
						a_units.units.push_back(UnitAt(a_units, i, data.x, data.y));
						a_units.extents.push_back({ data.base, data.top });
						a_units.refs.push_back(CrownUnits::kNone);
					}
					++i;
					continue;
				}
				const auto it = trunks.empty() ? trunkOfPiece.end() : trunkOfPiece.find(roots[i]);
				add(i, it == trunkOfPiece.end() ? kStill : trunkSections[it->second]);
				++i;
			}
			if (!segments.empty()) {
				a_units.units.shrink_to_fit();
				return BuildCrown(block, a_units, a_out);
			}
		} else if (allQuads) {
			// Billboard crowns (far LOD rings, billboard-only trees): each card bends from its bottom edge,
			// and crossed cards share the random through their rounded centre
			for (uint32_t c = 0; c + 3 < vertices.count; c += 4) {
				const auto q = GetQuadBounds(vertices, c);
				writer.Add(c, OwnFootSection(q.cx, q.cy, q.base, q.top, worldScale));
			}
		} else if ((a_shape.treeName || a_treeModSupport) && worldScale < kFarRingScale && indices) {
			// 3D crowns in the LOD4 ring (DynDOLOD's 'treepassthru' shape and tree-mod crowns): a crown is many small leaf
			// pieces, so the pieces whose boxes overlap form one tree that bends as a whole, from its trunk card when it has
			// one, otherwise from its ground. A group too wide to be one tree bends piece by piece.
			const float crownRadius = CrownRadius(worldScale);
			const auto roots = PieceRoots(indices, triangleCount, vertices.count);
			std::unordered_map<uint32_t, uint32_t> pieceOfRoot;
			std::vector<Piece> pieces;
			std::vector<uint32_t> pieceOfVertex(vertices.count);
			for (uint32_t i = 0; i < vertices.count; ++i) {
				const auto [it, added] = pieceOfRoot.try_emplace(roots[i], static_cast<uint32_t>(pieces.size()));
				if (added)
					pieces.emplace_back();
				pieceOfVertex[i] = it->second;
				pieces[it->second].Add(vertices(i));
			}

			// Pieces whose boxes overlap join one group. Each piece goes into every grid cell its box covers, so two
			// overlapping boxes always share a cell; a piece wider than a tree is checked against every piece instead
			std::vector<uint32_t> group(pieces.size());
			std::iota(group.begin(), group.end(), 0u);
			const auto find = [&](uint32_t a) {
				while (group[a] != a) {
					group[a] = group[group[a]];
					a = group[a];
				}
				return a;
			};
			const auto overlaps = [](const Piece& a_a, const Piece& a_b) {
				return a_a.minX <= a_b.maxX && a_b.minX <= a_a.maxX && a_a.minY <= a_b.maxY && a_b.minY <= a_a.maxY;
			};
			// Cells about as wide as most gridded pieces: big pieces then cover a few cells, not dozens, and small
			// leaves still get small cells. Pieces wider than a tree stay out of the grid, so they do not count.
			const float maxPieceWidth = kMaxTreeWidth * crownRadius;
			std::vector<float> widths;
			widths.reserve(pieces.size());
			for (const auto& piece : pieces) {
				if (const float width = piece.Width(); width <= maxPieceWidth)
					widths.push_back(width);
			}
			const auto typicalWidth = widths.begin() + widths.size() * 9 / 10;
			if (!widths.empty())
				std::ranges::nth_element(widths, typicalWidth);
			const float groupCell = std::max(std::clamp(widths.empty() ? 0.0f : *typicalWidth, kGroupCell * crownRadius, maxPieceWidth), 1.0f);
			const auto groupCellOf = [groupCell](float a_value) { return static_cast<int>(std::floor(a_value / groupCell)); };
			std::unordered_map<int64_t, std::vector<uint32_t>> cells;
			std::vector<uint32_t> widePieces;
			// The piece that last looked at each piece, so a pair sharing several cells is tested once
			std::vector<uint32_t> seenBy(pieces.size(), UINT32_MAX);
			for (uint32_t a = 0; a < pieces.size(); ++a) {
				const auto& pa = pieces[a];
				if (pa.Width() > maxPieceWidth) {
					widePieces.push_back(a);
					continue;
				}
				const int x0 = groupCellOf(pa.minX), x1 = groupCellOf(pa.maxX);
				const int y0 = groupCellOf(pa.minY), y1 = groupCellOf(pa.maxY);
				// Unions below only attach other roots to rootA, so it stays this piece's root
				const uint32_t rootA = find(a);
				for (int cy = y0; cy <= y1; ++cy) {
					for (int cx = x0; cx <= x1; ++cx) {
						auto& cell = cells[CellKey(cx, cy)];
						for (const uint32_t b : cell) {
							if (seenBy[b] == a)
								continue;
							seenBy[b] = a;
							// Pieces already in this piece's group need no test
							const uint32_t rootB = find(b);
							if (rootB != rootA && overlaps(pa, pieces[b]))
								group[rootB] = rootA;
						}
						cell.push_back(a);
					}
				}
			}
			for (const uint32_t w : widePieces) {
				for (uint32_t b = 0; b < pieces.size(); ++b) {
					if (b != w && overlaps(pieces[w], pieces[b]))
						group[find(b)] = find(w);
				}
			}

			// Each group no wider than a tree is one: its index in a_units.trees, or kNone
			std::unordered_map<uint32_t, Piece> groups;
			for (uint32_t a = 0; a < pieces.size(); ++a)
				groups[find(a)].Merge(pieces[a]);
			std::unordered_map<uint32_t, uint32_t> treeOfGroup;
			for (const auto& [root, box] : groups) {
				const float width = box.Width();
				if (width > kMaxTreeWidth * crownRadius) {
					treeOfGroup[root] = CrownUnits::kNone;
					continue;
				}
				treeOfGroup[root] = static_cast<uint32_t>(a_units.trees.size());
				a_units.trees.push_back({ box.X(), box.Y(), 0.5f * width, box.minZ, box.maxZ });
			}
			// Each crown registers its trees for the trunk segments of this block, once per shape
			if (block.crownShapes.insert(a_shapeKey).second && !a_units.trees.empty()) {
				++block.generation;
				for (const auto& tree : a_units.trees) {
					block.treeGrid[CellKey(CellOf(tree.x), CellOf(tree.y))].push_back(static_cast<int>(block.trees.size()));
					block.trees.push_back(tree);
				}
			}

			// A unit per run of one tree's vertices, or of one piece of a group too wide to be one tree
			a_units.rebuild = CrownUnits::Rebuild::Trees;
			PlaceUnits(a_units, vertices, worldScale);
			std::uint64_t last = UINT64_MAX;
			for (uint32_t i = 0; i < vertices.count; ++i) {
				const uint32_t piece = pieceOfVertex[i];
				const uint32_t tree = treeOfGroup.at(find(piece));
				const std::uint64_t owner = tree != CrownUnits::kNone ? tree : (1ull << 32) | piece;
				if (owner == last)
					continue;
				last = owner;
				if (tree != CrownUnits::kNone) {
					a_units.units.push_back(UnitAt(a_units, i, 0.0f, 0.0f));
					a_units.extents.push_back({});
				} else {
					const auto& box = pieces[piece];
					a_units.units.push_back(UnitAt(a_units, i, box.X(), box.Y()));
					a_units.extents.push_back({ box.minZ, box.maxZ });
				}
				a_units.refs.push_back(tree);
			}
			a_units.units.shrink_to_fit();
			a_units.extents.shrink_to_fit();
			a_units.refs.shrink_to_fit();
			return BuildCrown(block, a_units, a_out);
		} else if (a_shape.treeName) {
			// A 'treepassthru' shape that is not all quads (external billboards, LOD tree models): each connected
			// piece bends from its own foot, and the pieces of one tree share the random through their rounded centre
			if (!indices)
				return Built::Still;
			const auto roots = PieceRoots(indices, triangleCount, vertices.count);
			std::unordered_map<uint32_t, Piece> pieces;
			for (uint32_t i = 0; i < vertices.count; ++i)
				pieces[roots[i]].Add(vertices(i));
			std::unordered_map<uint32_t, Section> sections;
			for (const auto& [root, piece] : pieces) {
				// Flat bits stay still
				const bool flat = piece.maxZ - piece.minZ <= 8.0f;
				sections[root] = flat ? kStill : OwnFootSection(piece.X(), piece.Y(), piece.minZ, piece.maxZ, worldScale);
			}
			for (uint32_t i = 0; i < vertices.count; ++i)
				if (!i || roots[i] != roots[i - 1])
					writer.Add(i, sections[roots[i]]);
		} else {
			PlaceUnits(a_units, vertices, worldScale);
			a_units.treeMod = a_treeModSupport;
			auto& units = a_units.units;
			const auto unit = [&](uint32_t a_first, float a_x, float a_y) { return UnitAt(a_units, a_first, a_x, a_y); };
			if (a_treeModSupport) {
				// Each connected piece (a branch, a leaf cluster) follows one trunk card, so it never tears between two trees.
				// A piece so wide that it spans several trees follows the nearest card per vertex.
				const float widest = 4.0f * CrownRadius(worldScale);
				const bool farRing = worldScale >= kFarRingScale;
				const auto roots = PieceRoots(indices, triangleCount, vertices.count);
				std::unordered_map<uint32_t, Piece> pieces;
				for (uint32_t i = 0; i < vertices.count; ++i)
					pieces[roots[i]].Add(vertices(i));
				for (uint32_t i = 0; i < vertices.count; ++i) {
					const auto& piece = pieces[roots[i]];
					if (!farRing && (piece.maxX - piece.minX > widest || piece.maxY - piece.minY > widest)) {
						const auto p = vertices(i);
						units.push_back(unit(i, p.x, p.y));
					} else if (!i || roots[i] != roots[i - 1]) {
						units.push_back(unit(i, piece.X(), piece.Y()));
						if (farRing)
							a_units.extents.push_back({ piece.minZ, piece.maxZ });
					}
				}
			} else {
				units.reserve(vertices.count);
				for (uint32_t i = 0; i < vertices.count; ++i) {
					const auto p = vertices(i);
					units.push_back(unit(i, p.x, p.y));
				}
			}
			units.shrink_to_fit();
			a_units.extents.shrink_to_fit();
			const auto built = BuildCrown(block, a_units, a_out);
			// Without tree mods a crown is done once it found its trunks
			if (built != Built::Waiting && !a_units.FollowsBlock())
				a_units = {};
			return built;
		}

		writer.Write(vertices.count, a_out);
		return Built::Data;
	}

	Built BuildCrown(const Block& a_block, const CrownUnits& a_units, BendRows& a_out)
	{
		const float crownRadius = CrownRadius(a_units.worldScale);
		SectionWriter writer;
		if (a_units.rebuild == CrownUnits::Rebuild::Trees) {
			for (std::size_t u = 0; u < a_units.units.size(); ++u) {
				const auto& unit = a_units.units[u];
				if (const auto tree = a_units.refs[u]; tree != CrownUnits::kNone) {
					writer.Add(unit.first, TreeSection(a_block, a_units.trees[tree], crownRadius, a_units.worldScale, -1.0f / crownRadius));
					continue;
				}
				// A piece of a group that spans several trees follows the nearest card, or bends from its own foot
				const float x = a_units.X(unit), y = a_units.Y(unit);
				const auto& extent = a_units.extents[u];
				if (const auto* card = NearestCardWithin(a_block, x, y, 1.2f * crownRadius))
					writer.Add(unit.first, CardSection(*card, crownRadius));
				else
					// Flat bits stay still
					writer.Add(unit.first, extent.top - extent.base > 8.0f ? OwnFootSection(x, y, extent.base, extent.top, a_units.worldScale) : kStill);
			}
		} else if (a_units.rebuild == CrownUnits::Rebuild::Segments) {
			bool sways = false;
			for (std::size_t u = 0; u < a_units.units.size(); ++u) {
				const auto& unit = a_units.units[u];
				const auto ref = a_units.refs[u];
				const auto& extent = a_units.extents[u];
				const auto section = ref != CrownUnits::kNone ? a_units.fixed[ref] :
				                                                SegmentSection(a_block, { a_units.X(unit), a_units.Y(unit), extent.base, extent.top }, crownRadius, a_units.worldScale);
				sways = sways || section != kStill;
				writer.Add(unit.first, section);
			}
			if (!sways)
				return Built::Still;
		} else if (a_units.treeMod) {
			// Each unit follows the trunk card nearest its centre. One with no card near stays still (full 3D LOD trees with real
			// trunks), but in the far rings tree-mod billboards are not plain quads and have no trunk cards, so each bends from its
			// own foot there.
			const bool farRing = a_units.worldScale >= kFarRingScale;
			if (a_block.cards.empty() && !farRing)
				return Built::Waiting;
			bool sways = false;
			for (std::size_t u = 0; u < a_units.units.size(); ++u) {
				const auto& unit = a_units.units[u];
				const float x = a_units.X(unit), y = a_units.Y(unit);
				const auto* card = NearestCardWithin(a_block, x, y, 1.2f * crownRadius);
				const auto extent = !card && farRing ? a_units.extents[u] : CrownUnits::Extent{};
				const bool ownFoot = extent.top - extent.base > 8.0f;
				sways = sways || card || ownFoot;
				writer.Add(unit.first, card ? CardSection(*card, crownRadius) : ownFoot ? OwnFootSection(x, y, extent.base, extent.top, a_units.worldScale) : kStill);
			}
			if (!sways)
				return Built::Still;
		} else {
			// 3D crowns follow the nearest trunk card of their block; until those trunks are drawn, the crown stays still
			if (a_block.cards.empty())
				return Built::Waiting;
			for (const auto& unit : a_units.units) {
				const float x = a_units.X(unit), y = a_units.Y(unit);
				const auto* card = NearestCard(a_block, x, y);
				writer.Add(unit.first, card ? CardSection(*card, crownRadius) : EvenSection(0.6f, Hash01(x * 0.01f, y * 0.01f), 1.0f, 0.5f));
			}
		}
		writer.Write(a_units.vertexCount, a_out);
		return Built::Data;
	}

	ID3D11ShaderResourceView* BendWeights::Get(RE::BSGeometry* a_geometry, Kind a_kind, bool a_treeModSupport)
	{
		ShapeData shape;
		const void* vertexBuffer = nullptr;
		if (!a_geometry || a_kind == Kind::None || !GetShapeData(a_geometry, shape, vertexBuffer))
			return nullptr;

		const VertexView vertices{ shape.positions, shape.stride, shape.vertexCount };
		const auto firstVertex = vertices(0);
		const float now = NowSeconds();
		const uint64_t blockKey = BlockKey(a_geometry->world.translate.x, a_geometry->world.translate.y);
		if (auto it = entries.find(vertexBuffer); it != entries.end()) {
			auto& entry = it->second;
			if (entry.vertexCount == vertices.count && entry.firstVertex[0] == firstVertex.x && entry.firstVertex[1] == firstVertex.y && entry.firstVertex[2] == firstVertex.z) {
				entry.lastSeen = now;
				const auto generation = blockGenerations.find(entry.blockKey);
				const bool stale = entry.followsCards &&
				                   (generation == blockGenerations.end() ? 0u : generation->second) != entry.generation;
				// A build whose buffer could not be created is tried again a little later, stale or not
				const bool failed = entry.retryAt > 0.0f;
				const bool waitingToRetry = failed && now < entry.retryAt;
				if ((stale || failed) && !waitingToRetry && !entry.pendingJob) {
					entry.retryAt = 0.0f;
					entry.pendingJob = Queue(blockKey, vertexBuffer, shape, CopyPositions(vertices), a_kind, a_treeModSupport);
				}
				// The old data stays bound until its rebuild lands
				return entry.srv.get();
			}
			// The vertex buffer address was reused by another shape
			entries.erase(it);
		}

		Entry entry;
		entry.vertexCount = vertices.count;
		entry.firstVertex[0] = firstVertex.x;
		entry.firstVertex[1] = firstVertex.y;
		entry.firstVertex[2] = firstVertex.z;
		entry.lastSeen = now;
		entry.blockKey = blockKey;
		entry.pendingJob = Queue(blockKey, vertexBuffer, shape, CopyPositions(vertices), a_kind, a_treeModSupport);
		entries.insert_or_assign(vertexBuffer, std::move(entry));
		return nullptr;
	}

	uint64_t BendWeights::Queue(uint64_t a_blockKey, const void* a_vertexBuffer, const ShapeData& a_shape, std::vector<RE::NiPoint3>&& a_positions, Kind a_kind, bool a_treeModSupport)
	{
		Job job;
		job.id = nextJob++;
		job.epoch = epoch;
		job.vertexBuffer = a_vertexBuffer;
		job.blockKey = a_blockKey;
		job.kind = a_kind;
		job.treeModSupport = a_treeModSupport;
		job.treeName = a_shape.treeName;
		job.worldScale = a_shape.worldScale;
		job.triangleCount = a_shape.triangleCount;
		job.positions = std::move(a_positions);
		if (a_shape.indices)
			job.indices.assign(a_shape.indices, a_shape.indices + static_cast<size_t>(a_shape.triangleCount) * 3);

		const uint64_t id = job.id;
		Builder().Post([this, job = std::move(job)] {
			auto result = Build(job);
			std::scoped_lock lock(resultsMutex);
			results.push_back(std::move(result));
		});
		return id;
	}

	BendWeights::Result BendWeights::Build(const Job& a_job)
	{
		ZoneScopedN("TreeWind::BuildBendWeights");
		static_assert(sizeof(RE::NiPoint3) == 3 * sizeof(float));
		ShapeData shape;
		shape.positions = reinterpret_cast<const std::uint8_t*>(a_job.positions.data());
		shape.stride = sizeof(RE::NiPoint3);
		shape.vertexCount = static_cast<std::uint32_t>(a_job.positions.size());
		shape.indices = a_job.indices.empty() ? nullptr : a_job.indices.data();
		shape.triangleCount = a_job.triangleCount;
		shape.worldScale = a_job.worldScale;
		shape.treeName = a_job.treeName;
		auto& block = blocks[a_job.blockKey];

		Result result;
		result.id = a_job.id;
		result.epoch = a_job.epoch;
		result.vertexBuffer = a_job.vertexBuffer;
		result.blockKey = a_job.blockKey;
		BendRows data;
		CrownUnits units;
		const auto built = BuildBendData(block, a_job.vertexBuffer, shape, a_job.kind, a_job.treeModSupport, data, units);
		result.generation = block.generation;
		result.followsCards = !units.units.empty();
		if (built != Built::Data)
			return result;

		D3D11_BUFFER_DESC bufferDesc{};
		bufferDesc.ByteWidth = static_cast<UINT>(data.size() * sizeof(std::uint32_t));
		bufferDesc.Usage = D3D11_USAGE_IMMUTABLE;
		bufferDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		const D3D11_SUBRESOURCE_DATA initData{ data.data(), 0, 0 };
		// The device is free-threaded, so the build thread creates the buffer too
		winrt::com_ptr<ID3D11Buffer> buffer;
		if (FAILED(globals::d3d::device->CreateBuffer(&bufferDesc, &initData, buffer.put()))) {
			result.gpuFailed = true;
			return result;
		}
		Util::SetResourceName(buffer.get(), "TreeWind::BendWeights");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.NumElements = static_cast<UINT>(data.size() / 4);
		if (FAILED(globals::d3d::device->CreateShaderResourceView(buffer.get(), &srvDesc, result.srv.put()))) {
			result.gpuFailed = true;
			return result;
		}
		Util::SetResourceName(result.srv.get(), "TreeWind::BendWeights SRV");
		return result;
	}

	void BendWeights::Commit()
	{
		std::vector<Result> done;
		{
			std::scoped_lock lock(resultsMutex);
			done.swap(results);
		}
		for (auto& result : done) {
			// Built before a Clear
			if (result.epoch != epoch)
				continue;
			// Results arrive in build order, so the last one holds the block's current generation
			blockGenerations[result.blockKey] = result.generation;
			const auto it = entries.find(result.vertexBuffer);
			if (it == entries.end() || it->second.pendingJob != result.id)
				continue;
			auto& entry = it->second;
			if (result.gpuFailed) {
				// Keeps any data already bound and retries later, unlike a shape left still on purpose
				entry.pendingJob = 0;
				entry.retryAt = NowSeconds() + kRetrySeconds;
				continue;
			}
			entry.srv = std::move(result.srv);
			entry.generation = result.generation;
			entry.followsCards = result.followsCards;
			entry.pendingJob = 0;
		}
	}

	void BendWeights::Clear()
	{
		++epoch;
		entries.clear();
		blockGenerations.clear();
		if (builder) {
			// Queued builds belong to the old settings: drop them and wait for the running one; a new lane takes the next
			builder->Stop();
			builder.reset();
		}
		blocks.clear();
	}

	BendWeights::BuildLane& BendWeights::Builder()
	{
		// Builds are long CPU work, so they run in the scheduler's background arena, not on the blocking lane.
		if (!builder)
			builder = std::make_unique<BuildLane>(RenderGraph::Frame::LaneDesc{ "tree wind bend data", RenderGraph::Frame::Executor::Background },
				[](std::function<void()>& a_job) { a_job(); });
		return *builder;
	}

	BendWeights::~BendWeights()
	{
		// Queued builds would create buffers during shutdown: drop them and wait for the running one
		if (builder) {
			builder->Stop();
			builder.reset();
		}
	}

	void BendWeights::Evict()
	{
		const float now = NowSeconds();
		std::erase_if(entries, [now](const auto& a_entry) { return now - a_entry.second.lastSeen > kEvictSeconds; });
		// A block lives only while one of its shapes does, so its cards do not pile up
		std::unordered_set<uint64_t> liveBlocks;
		for (const auto& [vertexBuffer, entry] : entries)
			liveBlocks.insert(entry.blockKey);
		std::erase_if(blockGenerations, [&liveBlocks](const auto& a_block) { return !liveBlocks.contains(a_block.first); });
		// Builds queued from here on run after this, so they never lose a block they just made
		if (builder)
			builder->Post([this, liveBlocks = std::move(liveBlocks)] {
				std::erase_if(blocks, [&liveBlocks](const auto& a_block) { return !liveBlocks.contains(a_block.first); });
			});
	}
}
