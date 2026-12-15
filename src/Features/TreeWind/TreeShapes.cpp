#include "TreeShapes.h"

#include <DirectXPackedVector.h>
#include <cfloat>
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
		// Neighbouring trunk-card quads pair up when their centres are closer than this, in model units
		constexpr float kPairDistance = 8.0f;
		// Bend data of a shape not drawn for this many game seconds is freed
		constexpr float kEvictSeconds = 60.0f;
		// A build whose buffer could not be created is retried after this many game seconds
		constexpr float kRetrySeconds = 5.0f;
		// LOD8 and LOD16 shapes have a world scale of 8 and 16, LOD4 shapes 4
		constexpr float kFarRingScale = 6.0f;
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

		bool IsTreeShapeName(const RE::BSGeometry* a_geometry)
		{
			// DynDOLOD names the tree LOD shape of an object LOD block 'treepassthru', whatever billboard type made it
			const char* name = a_geometry->name.c_str();
			return name && std::strcmp(name, "treepassthru") == 0;
		}

		bool IsAllQuads(RE::BSGeometry* a_geometry)
		{
			auto triShape = a_geometry->AsTriShape();
			if (!triShape)
				return false;
			const auto& data = triShape->GetTrishapeRuntimeData();
			return data.triangleCount > 0 && data.vertexCount == 2u * data.triangleCount;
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

		uint64_t BlockKey(const RE::BSGeometry* a_geometry)
		{
			const auto x = static_cast<int32_t>(a_geometry->world.translate.x);
			const auto y = static_cast<int32_t>(a_geometry->world.translate.y);
			return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(y);
		}

		int64_t CellKey(int a_cx, int a_cy)
		{
			return (static_cast<int64_t>(a_cx) << 32) ^ static_cast<uint32_t>(a_cy);
		}

		int CellOf(float a_value)
		{
			return static_cast<int>(std::floor(a_value / kCellSize));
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
			const void* vertexBuffer = nullptr;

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

		bool GetVertices(RE::BSGeometry* a_geometry, VertexView& a_out)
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

			a_out = { rendererData->rawVertexData, stride, triShape->GetTrishapeRuntimeData().vertexCount, rendererData->vertexBuffer };
			return a_out.count > 0;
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

		void AddCard(BendWeights::Block& a_block, BendWeights::TrunkCard a_card, float a_worldScale)
		{
			// Crossed card pairs of one tree share its random and scale
			const BendWeights::TrunkCard* twin = nullptr;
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

		const BendWeights::TrunkCard* NearestCard(const BendWeights::Block& a_block, float a_x, float a_y)
		{
			const int cx = CellOf(a_x), cy = CellOf(a_y);
			const BendWeights::TrunkCard* best = nullptr;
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
		const BendWeights::TrunkCard* NearestCardWithin(const BendWeights::Block& a_block, float a_x, float a_y, float a_maxDistance)
		{
			const int cx = CellOf(a_x), cy = CellOf(a_y);
			const int reach = static_cast<int>(std::ceil(a_maxDistance / kCellSize));
			const BendWeights::TrunkCard* best = nullptr;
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

		// The random and sway scale of a tree from its centre and height, the same for the crown and the trunk
		float TreeRandom(float a_x, float a_y)
		{
			return Hash01(std::round(a_x / 8.0f), std::round(a_y / 8.0f));
		}

		float TreeScaleAt(float a_x, float a_y, float a_height, float a_worldScale)
		{
			const float rx = std::round(a_x / 8.0f), ry = std::round(a_y / 8.0f);
			return TreeScale(std::max(a_height, 1.0f), a_worldScale, Hash01(ry * 1.37f + 11.0f, rx * 0.71f - 5.0f));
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
		bool SegmentOfTree(const BendWeights::Segment& a_segment, const BendWeights::CrownTree& a_tree, float a_crownRadius)
		{
			const float reach = SegmentReach(a_tree.radius, a_crownRadius);
			return a_segment.base < a_tree.top && (a_segment.x - a_tree.x) * (a_segment.x - a_tree.x) + (a_segment.y - a_tree.y) * (a_segment.y - a_tree.y) < reach * reach;
		}

		// The tree's ground: the foot of the lowest segment under it, or the bottom of its crown
		float TreeGround(const BendWeights::Block& a_block, const BendWeights::CrownTree& a_tree, float a_crownRadius)
		{
			float ground = a_tree.crownBase;
			ForCells(a_block.segmentGrid, a_tree.x, a_tree.y, SegmentReach(a_tree.radius, a_crownRadius), [&](int a_index) {
				const auto& segment = a_block.segments[a_index];
				if (SegmentOfTree(segment, a_tree, a_crownRadius))
					ground = std::min(ground, segment.base);
			});
			return ground;
		}

		// The tree a segment belongs to, or -1: the nearest whose reach holds it
		int TreeOfSegment(const BendWeights::Block& a_block, const BendWeights::Segment& a_segment, float a_crownRadius)
		{
			int best = -1;
			float bestDistance = FLT_MAX;
			// A tree's reach is at most kSegmentShare of half the widest tree group
			ForCells(a_block.treeGrid, a_segment.x, a_segment.y, std::max(kSegmentReach, kSegmentShare * 0.5f * kMaxTreeWidth) * a_crownRadius, [&](int a_index) {
				const auto& tree = a_block.trees[a_index];
				const float distance = (a_segment.x - tree.x) * (a_segment.x - tree.x) + (a_segment.y - tree.y) * (a_segment.y - tree.y);
				if (distance < bestDistance && SegmentOfTree(a_segment, tree, a_crownRadius)) {
					bestDistance = distance;
					best = a_index;
				}
			});
			return best;
		}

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

	Kind Classify(const RE::BSRenderPass* a_pass, bool a_treeModSupport)
	{
		const auto property = a_pass ? a_pass->shaderProperty : nullptr;
		const auto geometry = a_pass ? a_pass->geometry : nullptr;
		if (!property || !geometry)
			return Kind::None;

		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (!property->flags.all(Flag::kVertexColors) || !property->flags.none(Flag::kLODObjects, Flag::kHDLODObjects, Flag::kTreeAnim, Flag::kLODLandscape))
			return Kind::None;

		// DynDOLOD's merged object LOD geometry; loaded plants with the same flags are plain BSTriShapes
		static REL::Relocation<const RE::NiRTTI*> subIndexTriShapeRTTI{ RE::BSSubIndexTriShape::Ni_RTTI };
		if (geometry->GetRTTI() != subIndexTriShapeRTTI.get())
			return Kind::None;

		if (IsTreeShapeName(geometry))
			return Kind::Crown;

		// 3D LOD crowns
		if (property->flags.all(Flag::kTwoSided) && property->flags.any(Flag::kRimLighting, Flag::kSoftLighting))
			return Kind::Crown;

		const bool allQuads = IsAllQuads(geometry);
		if (property->flags.none(Flag::kTwoSided, Flag::kRimLighting, Flag::kSoftLighting)) {
			// 3D LOD trunks are flat crossed cards: quads only, which rocks and buildings with the same flags are not.
			// Tree mods merge the cards with 3D trunks and stumps; the bend data then looks for the cards.
			return allQuads || (a_treeModSupport && geometry->AsTriShape()) ? Kind::Trunk : Kind::None;
		}

		// Tree-mod crowns: two-sided without rim or soft lighting, never all quads, and only in the LOD4 ring;
		// at LOD8 and LOD16 the tree-mod trees are billboards and these shapes are not trees
		if (a_treeModSupport && geometry->AsTriShape() && !allQuads && property->flags.all(Flag::kTwoSided) && geometry->world.scale < 6.0f)
			return Kind::Crown;

		return Kind::None;
	}

	ID3D11ShaderResourceView* BendWeights::Get(RE::BSGeometry* a_geometry, Kind a_kind, bool a_treeModSupport)
	{
		VertexView vertices;
		if (!a_geometry || a_kind == Kind::None || !GetVertices(a_geometry, vertices))
			return nullptr;

		const auto firstVertex = vertices(0);
		const float now = globals::state->timer;
		if (auto it = entries.find(vertices.vertexBuffer); it != entries.end()) {
			auto& entry = it->second;
			if (entry.vertexCount == vertices.count && entry.firstVertex[0] == firstVertex.x && entry.firstVertex[1] == firstVertex.y && entry.firstVertex[2] == firstVertex.z) {
				entry.lastSeen = now;
				// Shapes that follow their block rebuild when it gains cards, trees or segments
				const auto generation = blockGenerations.find(entry.blockKey);
				const bool stale = entry.followsBlock && (generation == blockGenerations.end() ? 0u : generation->second) != entry.generation;
				// A build whose buffer could not be created is tried again a little later, stale or not
				const bool failed = entry.retryAt > 0.0f;
				const bool waitingToRetry = failed && now < entry.retryAt;
				if ((stale || failed) && !waitingToRetry && !entry.pendingJob) {
					entry.retryAt = 0.0f;
					entry.pendingJob = Queue(a_geometry, vertices.vertexBuffer, CopyPositions(vertices), a_kind, a_treeModSupport);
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
		entry.blockKey = BlockKey(a_geometry);
		entry.pendingJob = Queue(a_geometry, vertices.vertexBuffer, CopyPositions(vertices), a_kind, a_treeModSupport);
		entries.insert_or_assign(vertices.vertexBuffer, std::move(entry));
		return nullptr;
	}

	uint64_t BendWeights::Queue(RE::BSGeometry* a_geometry, const void* a_vertexBuffer, std::vector<RE::NiPoint3>&& a_positions, Kind a_kind, bool a_treeModSupport)
	{
		Job job;
		job.id = nextJob++;
		job.epoch = epoch;
		job.vertexBuffer = a_vertexBuffer;
		job.blockKey = BlockKey(a_geometry);
		job.kind = a_kind;
		job.treeModSupport = a_treeModSupport;
		job.allQuads = IsAllQuads(a_geometry);
		job.treeShapeName = IsTreeShapeName(a_geometry);
		job.worldScale = a_geometry->world.scale;
		job.positions = std::move(a_positions);
		if (const auto indices = a_geometry->GetGeometryRuntimeData().rendererData->rawIndexData)
			job.indices.assign(indices, indices + static_cast<size_t>(a_geometry->AsTriShape()->GetTrishapeRuntimeData().triangleCount) * 3);

		if (!builder)
			builder = std::make_unique<BS::thread_pool<>>(1);
		const uint64_t id = job.id;
		builder->detach_task([this, job = std::move(job)] {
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
		const VertexView vertices{ reinterpret_cast<const uint8_t*>(a_job.positions.data()), sizeof(RE::NiPoint3), static_cast<uint32_t>(a_job.positions.size()), a_job.vertexBuffer };
		auto& block = blocks[a_job.blockKey];
		const float worldScale = a_job.worldScale;
		const bool allQuads = a_job.allQuads;
		const uint16_t* indices = a_job.indices.empty() ? nullptr : a_job.indices.data();
		const auto triangleCount = static_cast<uint32_t>(a_job.indices.size() / 3);

		Result result;
		result.id = a_job.id;
		result.epoch = a_job.epoch;
		result.vertexBuffer = a_job.vertexBuffer;
		result.blockKey = a_job.blockKey;
		// A shape without bend data stays still; one that follows its block is rebuilt when the block gains
		// cards, trees or segments
		bool followsBlock = false;
		const auto finish = [&]() {
			result.generation = block.generation;
			result.followsBlock = followsBlock;
			return std::move(result);
		};

		// Per vertex: bend weight (0 base, 1 top), tree random, tree sway scale, distance from the trunk (0 trunk, 1 crown edge)
		std::vector<uint16_t> data(static_cast<size_t>(vertices.count) * 4, 0);
		const auto put = [&](uint32_t a_index, float a_bend, float a_random, float a_scale, float a_radial) {
			data[a_index * 4 + 0] = DirectX::PackedVector::XMConvertFloatToHalf(std::clamp(a_bend, 0.0f, 1.0f));
			data[a_index * 4 + 1] = DirectX::PackedVector::XMConvertFloatToHalf(a_random);
			data[a_index * 4 + 2] = DirectX::PackedVector::XMConvertFloatToHalf(a_scale);
			data[a_index * 4 + 3] = DirectX::PackedVector::XMConvertFloatToHalf(std::clamp(a_radial, 0.0f, 1.0f));
		};

		if (a_job.kind == Kind::Trunk) {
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
			std::vector<BendWeights::TrunkCard> trunks;
			std::vector<uint32_t> roots;
			std::unordered_map<uint32_t, size_t> trunkOfPiece;
			std::vector<BendWeights::Segment> segments;
			std::unordered_map<uint32_t, size_t> segmentOfPiece;
			if (!allQuads && indices) {
				const float crownRadius = kCrownRadius * 4.0f / std::max(worldScale, 0.01f);
				std::vector<bool> onCard(vertices.count, false);
				for (const auto c : cardStarts)
					for (uint32_t k = 0; k < 4; ++k)
						onCard[c + k] = true;
				roots = PieceRoots(indices, triangleCount, vertices.count);
				struct Box
				{
					float sumX = 0.0f, sumY = 0.0f, minX = FLT_MAX, maxX = -FLT_MAX, minY = FLT_MAX, maxY = -FLT_MAX, minZ = FLT_MAX, maxZ = -FLT_MAX;
					int count = 0;
					bool card = false;
				};
				std::unordered_map<uint32_t, Box> boxes;
				for (uint32_t i = 0; i < vertices.count; ++i) {
					const auto p = vertices(i);
					auto& box = boxes[roots[i]];
					box.sumX += p.x;
					box.sumY += p.y;
					box.minX = std::min(box.minX, p.x);
					box.maxX = std::max(box.maxX, p.x);
					box.minY = std::min(box.minY, p.y);
					box.maxY = std::max(box.maxY, p.y);
					box.minZ = std::min(box.minZ, p.z);
					box.maxZ = std::max(box.maxZ, p.z);
					box.card = box.card || onCard[i];
					++box.count;
				}
				for (const auto& [root, box] : boxes) {
					const float width = std::max(box.maxX - box.minX, box.maxY - box.minY);
					const float height = box.maxZ - box.minZ;
					if (!box.card && box.count >= 6 && width < 0.6f * crownRadius && height > 64.0f && height > 3.0f * width) {
						trunkOfPiece[root] = trunks.size();
						trunks.push_back({ box.sumX / box.count, box.sumY / box.count, box.minZ, box.maxZ });
					} else if (!box.card && worldScale < kFarRingScale && box.count >= 3 && width < kSegmentWidth * crownRadius) {
						// Part of a 3D trunk the merge cut into short pieces, or a small object: it bends with the
						// 3D crown above it, if there is one
						segmentOfPiece[root] = segments.size();
						segments.push_back({ box.sumX / box.count, box.sumY / box.count, box.minZ, box.maxZ });
					}
				}
			}

			// Each trunk registers its tree for the crowns of this block, once per shape
			if (block.trunkShapes.insert(vertices.vertexBuffer).second && (!cardStarts.empty() || !trunks.empty() || !segments.empty())) {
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
			// Segments wait for the crowns of their block
			followsBlock = !segments.empty();

			// Each segment bends with its tree, as the tree's crown does
			uint32_t segmentsBent = 0;
			if (!segments.empty()) {
				const float crownRadius = kCrownRadius * 4.0f / std::max(worldScale, 0.01f);
				// Per segment: the foot and top it bends between, and its tree's random and scale
				struct Bend
				{
					float base = 0.0f, top = 0.0f, random = 0.5f, scale = 0.0f;
				};
				std::vector<Bend> bendOfSegment(segments.size());
				std::unordered_map<int, Bend> bendOfTree;
				for (size_t s = 0; s < segments.size(); ++s) {
					const int treeIndex = TreeOfSegment(block, segments[s], crownRadius);
					if (treeIndex < 0)
						continue;
					++segmentsBent;
					const auto [it, added] = bendOfTree.try_emplace(treeIndex);
					if (added) {
						const auto& tree = block.trees[treeIndex];
						if (tree.card >= 0) {
							const auto& card = block.cards[tree.card];
							it->second = { card.base, card.top, card.random, card.scale };
						} else {
							const float ground = TreeGround(block, tree, crownRadius);
							it->second = { ground, tree.top, TreeRandom(tree.x, tree.y), TreeScaleAt(tree.x, tree.y, tree.top - ground, worldScale) };
						}
					}
					bendOfSegment[s] = it->second;
				}
				for (uint32_t i = 0; i < vertices.count && segmentsBent > 0; ++i) {
					const auto it = segmentOfPiece.find(roots[i]);
					if (it == segmentOfPiece.end())
						continue;
					const auto& bend = bendOfSegment[it->second];
					// A segment without a tree keeps scale 0, so the shader leaves it still
					if (bend.scale > 0.0f)
						put(i, (vertices(i).z - bend.base) / std::max(bend.top - bend.base, 1.0f), bend.random, bend.scale, 0.0f);
				}
			}
			if (cardStarts.empty() && trunks.empty() && segmentsBent == 0)
				return finish();

			for (uint32_t i = 0; i < vertices.count && !trunks.empty(); ++i) {
				const auto it = trunkOfPiece.find(roots[i]);
				if (it == trunkOfPiece.end())
					continue;
				const auto& trunk = trunks[it->second];
				const auto* card = NearestCard(block, trunk.x, trunk.y);
				put(i, (vertices(i).z - trunk.base) / std::max(trunk.top - trunk.base, 1.0f), card ? card->random : 0.5f, card ? card->scale : 1.0f, 0.0f);
			}
			// Each card bends from its own foot, with its tree's random and scale
			for (const auto c : cardStarts) {
				const auto q = GetQuadBounds(vertices, c);
				const auto* card = NearestCard(block, q.cx, q.cy);
				const float height = std::max(q.top - q.base, 1.0f);
				for (uint32_t k = 0; k < 4; ++k)
					put(c + k, (vertices(c + k).z - q.base) / height, card ? card->random : 0.5f, card ? card->scale : 1.0f, 0.0f);
			}
		} else if (allQuads) {
			// Billboard crowns (far LOD rings, billboard-only trees): each card bends from its bottom edge,
			// and crossed cards share the random through their rounded centre
			for (uint32_t c = 0; c + 3 < vertices.count; c += 4) {
				const auto q = GetQuadBounds(vertices, c);
				const float height = std::max(q.top - q.base, 1.0f);
				const float rx = std::round(q.cx / 8.0f), ry = std::round(q.cy / 8.0f);
				const float random = Hash01(rx, ry);
				const float scale = TreeScale(height, worldScale, Hash01(ry * 1.37f + 11.0f, rx * 0.71f - 5.0f));
				for (uint32_t k = 0; k < 4; ++k)
					put(c + k, (vertices(c + k).z - q.base) / height, random, scale, 0.6f);
			}
		} else if ((a_job.treeShapeName || a_job.treeModSupport) && worldScale < kFarRingScale && indices) {
			// 3D crowns in the LOD4 ring (DynDOLOD's 'treepassthru' shape and tree-mod crowns): a crown is many
			// small leaf pieces, so the pieces whose boxes overlap form one tree that bends as a whole, from its
			// trunk card when it has one, otherwise from its ground. A group too wide to be one tree bends piece
			// by piece.
			const float crownRadius = kCrownRadius * 4.0f / std::max(worldScale, 0.01f);
			const auto roots = PieceRoots(indices, triangleCount, vertices.count);
			struct Piece
			{
				float sumX = 0.0f, sumY = 0.0f, minX = FLT_MAX, maxX = -FLT_MAX, minY = FLT_MAX, maxY = -FLT_MAX, minZ = FLT_MAX, maxZ = -FLT_MAX;
				int count = 0;
			};
			std::unordered_map<uint32_t, uint32_t> pieceOfRoot;
			std::vector<Piece> pieces;
			std::vector<uint32_t> pieceOfVertex(vertices.count);
			for (uint32_t i = 0; i < vertices.count; ++i) {
				const auto [it, added] = pieceOfRoot.try_emplace(roots[i], static_cast<uint32_t>(pieces.size()));
				if (added)
					pieces.emplace_back();
				pieceOfVertex[i] = it->second;
				const auto p = vertices(i);
				auto& piece = pieces[it->second];
				piece.sumX += p.x;
				piece.sumY += p.y;
				piece.minX = std::min(piece.minX, p.x);
				piece.maxX = std::max(piece.maxX, p.x);
				piece.minY = std::min(piece.minY, p.y);
				piece.maxY = std::max(piece.maxY, p.y);
				piece.minZ = std::min(piece.minZ, p.z);
				piece.maxZ = std::max(piece.maxZ, p.z);
				++piece.count;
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
			const auto widthOf = [](const Piece& a_piece) { return std::max(a_piece.maxX - a_piece.minX, a_piece.maxY - a_piece.minY); };
			std::vector<float> widths;
			widths.reserve(pieces.size());
			for (const auto& piece : pieces) {
				if (const float width = widthOf(piece); width <= maxPieceWidth)
					widths.push_back(width);
			}
			const auto typicalWidth = widths.begin() + widths.size() * 9 / 10;
			std::ranges::nth_element(widths, typicalWidth);
			const float groupCell = std::max(std::clamp(widths.empty() ? 0.0f : *typicalWidth, kGroupCell * crownRadius, maxPieceWidth), 1.0f);
			const auto groupCellOf = [groupCell](float a_value) { return static_cast<int>(std::floor(a_value / groupCell)); };
			std::unordered_map<int64_t, std::vector<uint32_t>> cells;
			std::vector<uint32_t> widePieces;
			// The piece that last looked at each piece, so a pair sharing several cells is tested once
			std::vector<uint32_t> seenBy(pieces.size(), UINT32_MAX);
			for (uint32_t a = 0; a < pieces.size(); ++a) {
				const auto& pa = pieces[a];
				if (widthOf(pa) > maxPieceWidth) {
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

			struct Tree
			{
				float sumX = 0.0f, sumY = 0.0f, minX = FLT_MAX, maxX = -FLT_MAX, minY = FLT_MAX, maxY = -FLT_MAX, minZ = FLT_MAX, maxZ = -FLT_MAX;
				int count = 0;
				bool tooWide = false;
				BendWeights::CrownTree crown{};
				float ground = 0.0f, random = 0.5f, scale = 1.0f;
			};
			std::unordered_map<uint32_t, Tree> trees;
			for (uint32_t a = 0; a < pieces.size(); ++a) {
				const auto& piece = pieces[a];
				auto& tree = trees[find(a)];
				tree.sumX += piece.sumX;
				tree.sumY += piece.sumY;
				tree.minX = std::min(tree.minX, piece.minX);
				tree.maxX = std::max(tree.maxX, piece.maxX);
				tree.minY = std::min(tree.minY, piece.minY);
				tree.maxY = std::max(tree.maxY, piece.maxY);
				tree.minZ = std::min(tree.minZ, piece.minZ);
				tree.maxZ = std::max(tree.maxZ, piece.maxZ);
				tree.count += piece.count;
			}

			// Each tree follows the card under its crown, or bends from its ground
			for (auto& [root, tree] : trees) {
				const float width = std::max(tree.maxX - tree.minX, tree.maxY - tree.minY);
				tree.tooWide = width > kMaxTreeWidth * crownRadius;
				if (tree.tooWide)
					continue;
				auto& crown = tree.crown;
				crown = { tree.sumX / tree.count, tree.sumY / tree.count, 0.5f * width, tree.minZ, tree.maxZ };
				if (const auto* card = NearestCardWithin(block, crown.x, crown.y, std::clamp(crown.radius, 0.3f * crownRadius, 1.2f * crownRadius))) {
					crown.card = static_cast<int>(card - block.cards.data());
					tree.ground = card->base;
					tree.random = card->random;
					tree.scale = card->scale;
				} else {
					tree.ground = TreeGround(block, crown, crownRadius);
					tree.random = TreeRandom(crown.x, crown.y);
					tree.scale = TreeScaleAt(crown.x, crown.y, crown.top - tree.ground, worldScale);
				}
			}
			// Each crown registers its trees for the trunk segments of this block once per shape. A rebuild that
			// finds a different card updates them, so the segments follow the same card as their crown.
			const auto [registered, newShape] = block.treesOfShape.try_emplace(vertices.vertexBuffer);
			bool changed = false;
			if (newShape) {
				for (const auto& [root, tree] : trees) {
					if (tree.tooWide)
						continue;
					const int index = static_cast<int>(block.trees.size());
					block.treeGrid[CellKey(CellOf(tree.crown.x), CellOf(tree.crown.y))].push_back(index);
					block.trees.push_back(tree.crown);
					registered->second.emplace_back(root, index);
					changed = true;
				}
			} else {
				for (const auto& [root, index] : registered->second) {
					const auto it = trees.find(root);
					if (it == trees.end() || it->second.tooWide)
						continue;
					auto& stored = block.trees[index];
					// The same shape rebuilds the same trees; another shape that reused a freed vertex buffer
					// address does not, and must not change the old shape's trees
					if (stored.x != it->second.crown.x || stored.y != it->second.crown.y)
						continue;
					if (stored.card != it->second.crown.card) {
						stored.card = it->second.crown.card;
						changed = true;
					}
				}
			}
			if (changed)
				++block.generation;
			// Trunk cards and segments drawn later can change the trees' cards and feet. Cards are only ever added,
			// so the rebuilds settle once the block's trunk shapes are in.
			followsBlock = true;

			std::vector<const Tree*> treeOfPiece(pieces.size());
			for (uint32_t a = 0; a < pieces.size(); ++a)
				treeOfPiece[a] = &trees.at(find(a));
			for (uint32_t i = 0; i < vertices.count; ++i) {
				const auto p = vertices(i);
				const uint32_t a = pieceOfVertex[i];
				const auto& tree = *treeOfPiece[a];
				if (!tree.tooWide) {
					const float top = tree.crown.card >= 0 ? block.cards[tree.crown.card].top : tree.crown.top;
					const float radial = std::sqrt((p.x - tree.crown.x) * (p.x - tree.crown.x) + (p.y - tree.crown.y) * (p.y - tree.crown.y)) / crownRadius;
					put(i, (p.z - tree.ground) / std::max(top - tree.ground, 1.0f), tree.random, tree.scale, radial);
					continue;
				}
				// A piece of a group that spans several trees follows the nearest card, or bends from its own foot
				const auto& piece = pieces[a];
				const float cx = piece.sumX / piece.count, cy = piece.sumY / piece.count;
				if (const auto* card = NearestCardWithin(block, cx, cy, 1.2f * crownRadius)) {
					const float radial = std::sqrt((p.x - card->x) * (p.x - card->x) + (p.y - card->y) * (p.y - card->y)) / crownRadius;
					put(i, (p.z - card->base) / std::max(card->top - card->base, 1.0f), card->random, card->scale, radial);
				} else {
					const float height = piece.maxZ - piece.minZ;
					// Flat bits stay still
					put(i, height > 8.0f ? (p.z - piece.minZ) / height : 0.0f, TreeRandom(cx, cy), TreeScaleAt(cx, cy, height, worldScale), 0.6f);
				}
			}
		} else if (a_job.treeShapeName) {
			// A 'treepassthru' shape that is not all quads (external billboards, LOD tree models): each connected
			// piece bends from its own foot, and the pieces of one tree share the random through their rounded centre
			if (!indices)
				return finish();
			const auto roots = PieceRoots(indices, triangleCount, vertices.count);
			struct Piece
			{
				float sumX = 0.0f, sumY = 0.0f, base = FLT_MAX, top = -FLT_MAX, random = 0.5f, scale = 1.0f;
				int count = 0;
			};
			std::unordered_map<uint32_t, Piece> pieces;
			for (uint32_t i = 0; i < vertices.count; ++i) {
				const auto p = vertices(i);
				auto& piece = pieces[roots[i]];
				piece.sumX += p.x;
				piece.sumY += p.y;
				piece.base = std::min(piece.base, p.z);
				piece.top = std::max(piece.top, p.z);
				++piece.count;
			}
			for (auto& [root, piece] : pieces) {
				const float rx = std::round(piece.sumX / piece.count / 8.0f), ry = std::round(piece.sumY / piece.count / 8.0f);
				piece.random = Hash01(rx, ry);
				piece.scale = TreeScale(std::max(piece.top - piece.base, 1.0f), worldScale, Hash01(ry * 1.37f + 11.0f, rx * 0.71f - 5.0f));
			}
			for (uint32_t i = 0; i < vertices.count; ++i) {
				const auto& piece = pieces[roots[i]];
				const float height = piece.top - piece.base;
				// Flat bits stay still
				put(i, height > 8.0f ? (vertices(i).z - piece.base) / height : 0.0f, piece.random, piece.scale, 0.6f);
			}
		} else if (a_job.treeModSupport) {
			// Tree-mod crowns: each connected piece (a branch, a leaf cluster) follows the ONE trunk card nearest its
			// centre, so a piece never tears between two trees; a piece with no card near stays still (full 3D LOD trees
			// with real trunks). In the far rings tree-mod billboards are not plain quads and have no trunk cards, so
			// each piece there bends from its own foot.
			const bool farRing = worldScale >= kFarRingScale;
			followsBlock = true;
			if (block.cards.empty() && !farRing)
				return finish();
			const float crownRadius = kCrownRadius * 4.0f / std::max(worldScale, 0.01f);
			const float maxDistance = 1.2f * crownRadius;
			const auto roots = PieceRoots(indices, triangleCount, vertices.count);
			struct Piece
			{
				float sumX = 0.0f, sumY = 0.0f, minX = FLT_MAX, maxX = -FLT_MAX, minY = FLT_MAX, maxY = -FLT_MAX, minZ = FLT_MAX, maxZ = -FLT_MAX;
				int count = 0;
				bool ownFoot = false;
				bool perVertex = false;  // one piece spans several trees: nearest card per vertex
				const BendWeights::TrunkCard* card = nullptr;
			};
			std::unordered_map<uint32_t, Piece> pieces;
			for (uint32_t i = 0; i < vertices.count; ++i) {
				const auto p = vertices(i);
				auto& piece = pieces[roots[i]];
				piece.sumX += p.x;
				piece.sumY += p.y;
				piece.minX = std::min(piece.minX, p.x);
				piece.maxX = std::max(piece.maxX, p.x);
				piece.minY = std::min(piece.minY, p.y);
				piece.maxY = std::max(piece.maxY, p.y);
				piece.minZ = std::min(piece.minZ, p.z);
				piece.maxZ = std::max(piece.maxZ, p.z);
				++piece.count;
			}
			uint64_t matched = 0;
			for (auto& [root, piece] : pieces) {
				const float cx = piece.sumX / piece.count, cy = piece.sumY / piece.count;
				if (farRing) {
					piece.card = block.cards.empty() ? nullptr : NearestCardWithin(block, cx, cy, maxDistance);
					piece.ownFoot = !piece.card && piece.maxZ - piece.minZ > 8.0f;
					matched += piece.card || piece.ownFoot;
					continue;
				}
				if (piece.maxX - piece.minX > 4.0f * crownRadius || piece.maxY - piece.minY > 4.0f * crownRadius) {
					piece.perVertex = true;
					continue;
				}
				piece.card = NearestCardWithin(block, cx, cy, maxDistance);
				matched += piece.card != nullptr;
			}
			for (uint32_t i = 0; i < vertices.count; ++i) {
				const auto p = vertices(i);
				const auto& piece = pieces[roots[i]];
				if (piece.ownFoot) {
					const float height = std::max(piece.maxZ - piece.minZ, 1.0f);
					const float rx = std::round(piece.sumX / piece.count / 8.0f), ry = std::round(piece.sumY / piece.count / 8.0f);
					put(i, (p.z - piece.minZ) / height, Hash01(rx, ry), TreeScale(height, worldScale, Hash01(ry * 1.37f + 11.0f, rx * 0.71f - 5.0f)), 0.6f);
					continue;
				}
				const auto* card = piece.perVertex ? NearestCardWithin(block, p.x, p.y, maxDistance) : piece.card;
				if (piece.perVertex && card)
					++matched;
				if (card) {
					const float height = std::max(card->top - card->base, 1.0f);
					const float radial = std::sqrt((p.x - card->x) * (p.x - card->x) + (p.y - card->y) * (p.y - card->y)) / crownRadius;
					put(i, (p.z - card->base) / height, card->random, card->scale, radial);
				}
			}
			if (matched == 0)
				return finish();
		} else {
			// 3D crowns follow the nearest trunk card of their block; until those trunks are drawn, the crown stays still
			if (block.cards.empty()) {
				followsBlock = true;
				return finish();
			}
			const float crownRadius = kCrownRadius * 4.0f / std::max(worldScale, 0.01f);
			for (uint32_t i = 0; i < vertices.count; ++i) {
				const auto p = vertices(i);
				if (const auto* card = NearestCard(block, p.x, p.y)) {
					const float height = std::max(card->top - card->base, 1.0f);
					const float radial = std::sqrt((p.x - card->x) * (p.x - card->x) + (p.y - card->y) * (p.y - card->y)) / crownRadius;
					put(i, (p.z - card->base) / height, card->random, card->scale, radial);
				} else {
					put(i, 0.6f, Hash01(p.x * 0.01f, p.y * 0.01f), 1.0f, 0.5f);
				}
			}
		}

		D3D11_BUFFER_DESC bufferDesc{};
		bufferDesc.ByteWidth = static_cast<UINT>(data.size() * sizeof(uint16_t));
		bufferDesc.Usage = D3D11_USAGE_IMMUTABLE;
		bufferDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		const D3D11_SUBRESOURCE_DATA initData{ data.data(), 0, 0 };
		// The device is free-threaded, so the build thread creates the buffer too
		winrt::com_ptr<ID3D11Buffer> buffer;
		if (FAILED(globals::d3d::device->CreateBuffer(&bufferDesc, &initData, buffer.put()))) {
			result.gpuFailed = true;
			return finish();
		}
		Util::SetResourceName(buffer.get(), "TreeWind::BendWeights");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.NumElements = vertices.count;
		if (FAILED(globals::d3d::device->CreateShaderResourceView(buffer.get(), &srvDesc, result.srv.put()))) {
			result.gpuFailed = true;
			return finish();
		}
		Util::SetResourceName(result.srv.get(), "TreeWind::BendWeights SRV");
		return finish();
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
				entry.retryAt = globals::state->timer + kRetrySeconds;
				continue;
			}
			entry.srv = std::move(result.srv);
			entry.generation = result.generation;
			entry.followsBlock = result.followsBlock;
			entry.pendingJob = 0;
		}
	}

	void BendWeights::Clear()
	{
		++epoch;
		entries.clear();
		blockGenerations.clear();
		if (builder) {
			// Queued builds belong to the old settings: drop them, then clear the blocks after the running one
			builder->purge();
			builder->detach_task([this] { blocks.clear(); });
		}
	}

	BendWeights::~BendWeights()
	{
		// Queued builds would create buffers during shutdown: drop them and wait for the running one
		if (builder) {
			builder->purge();
			builder.reset();
		}
	}

	void BendWeights::Evict()
	{
		const float now = globals::state->timer;
		std::erase_if(entries, [now](const auto& a_entry) { return now - a_entry.second.lastSeen > kEvictSeconds; });
		// A block lives only while one of its shapes does, so its cards do not pile up
		std::unordered_set<uint64_t> liveBlocks;
		for (const auto& [vertexBuffer, entry] : entries)
			liveBlocks.insert(entry.blockKey);
		std::erase_if(blockGenerations, [&liveBlocks](const auto& a_block) { return !liveBlocks.contains(a_block.first); });
		// Builds queued from here on run after this, so they never lose a block they just made
		if (builder)
			builder->detach_task([this, liveBlocks = std::move(liveBlocks)] {
				std::erase_if(blocks, [&liveBlocks](const auto& a_block) { return !liveBlocks.contains(a_block.first); });
			});
	}
}
