#include "SceneBvh.h"

#include "Utils/D3D.h"

#include <DirectXPackedVector.h>
#include <meshoptimizer.h>

#include "TriangleTreeAvx2.h"

#pragma warning(push, 0)
#define TINYBVH_IMPLEMENTATION
#define NO_THREADED_BUILDS
#include <tiny_bvh.h>
#pragma warning(pop)

namespace RTGIScene
{
	void Bounds::Add(const float3& a_point)
	{
		min = float3::Min(min, a_point);
		max = float3::Max(max, a_point);
	}

	void Bounds::Add(const Bounds& a_other)
	{
		min = float3::Min(min, a_other.min);
		max = float3::Max(max, a_other.max);
	}

	float Bounds::HalfArea() const
	{
		if (Empty())
			return 0.0f;
		const float3 size = max - min;
		return size.x * size.y + size.y * size.z + size.z * size.x;
	}

	namespace
	{
		struct Builder
		{
			std::vector<std::uint32_t>& order;

			// A child reference is a node index, or for a leaf kLeaf | (count - 1) << kCountShift | first index in the order
			static constexpr std::uint32_t kNone = 0xFFFFFFFFu;
			static constexpr std::uint32_t kLeaf = 0x80000000u;
			static constexpr std::uint32_t kCountShift = 28;
			static constexpr std::uint32_t kFirstMask = (1u << kCountShift) - 1;
			struct Node
			{
				std::array<Bounds, 2> bounds;
				std::array<std::uint32_t, 2> children{ kNone, kNone };
			};
			std::vector<Node> nodes;

			static float Axis(const float3& a_value, int a_axis) { return (&a_value.x)[a_axis]; }

			void Take(std::span<const tinybvh::BVH::BVHNode> a_tree, std::span<const std::uint32_t> a_order)
			{
				order.assign(a_order.begin(), a_order.end());

				const auto boundsOf = [](const tinybvh::BVH::BVHNode& a_node) {
					return Bounds{ { a_node.aabbMin.x, a_node.aabbMin.y, a_node.aabbMin.z }, { a_node.aabbMax.x, a_node.aabbMax.y, a_node.aabbMax.z } };
				};
				const auto& root = a_tree[0];
				nodes.reserve(a_tree.size() / 2 + 1);
				nodes.emplace_back();
				std::vector<std::pair<std::uint32_t, std::uint32_t>> stack;  // Index in nodes, and index of the first child in a_tree
				const auto refer = [&](const tinybvh::BVH::BVHNode& a_node) {
					if (a_node.isLeaf())
						return kLeaf | (a_node.triCount - 1) << kCountShift | a_node.leftFirst;
					const auto place = static_cast<std::uint32_t>(nodes.size());
					nodes.emplace_back();
					stack.push_back({ place, a_node.leftFirst });
					return place;
				};
				// An extra root with a single child, so that a tree of one leaf needs no special case
				const auto first = refer(root);
				nodes[0].bounds[0] = boundsOf(root);
				nodes[0].children[0] = first;
				while (!stack.empty()) {
					const auto [place, children] = stack.back();
					stack.pop_back();
					for (std::uint32_t side = 0; side < 2; ++side) {
						const auto& child = a_tree[children + side];
						const auto reference = refer(child);
						nodes[place].bounds[side] = boundsOf(child);
						nodes[place].children[side] = reference;
					}
				}
			}

			struct Child
			{
				Bounds bounds;
				std::uint32_t reference;  ///< See kLeaf
			};

			static BvhNode Pack(std::span<const Child> a_children)
			{
				constexpr float kSteps = 254.0f;  // One step is reserved for rounding outwards
				BvhNode node{};
				std::memset(node.low, 0xFF, sizeof(node.low));  // Inverted bounds, which no ray hits, for empty slots
				Bounds all;
				for (const auto& child : a_children)
					all.Add(child.bounds);
				if (all.Empty())
					all.Add(float3{});
				node.origin = all.min;
				for (int axis = 0; axis < 3; ++axis) {
					int exponent;
					std::frexp(std::max(Axis(all.max, axis) - Axis(all.min, axis), 1e-3f) / kSteps, &exponent);
					const float step = std::ldexp(1.0f, exponent);
					constexpr int kExponentBias = 127;
					node.scale |= static_cast<std::uint32_t>(exponent + kExponentBias) << (8 * axis);
					for (std::size_t i = 0; i < a_children.size(); ++i) {
						if (a_children[i].bounds.Empty())
							continue;
						const float low = std::clamp(std::floor((Axis(a_children[i].bounds.min, axis) - Axis(all.min, axis)) / step), 0.0f, kSteps);
						const float high = std::clamp(std::ceil((Axis(a_children[i].bounds.max, axis) - Axis(all.min, axis)) / step), low + 1.0f, kSteps + 1.0f);
						node.low[i / 4][axis][i % 4] = static_cast<std::uint8_t>(low);
						node.high[i / 4][axis][i % 4] = static_cast<std::uint8_t>(high);
					}
				}
				return node;
			}

			// Assigns each child to the slot of the node corner it is closest to. Traversal orders the slots by ray octant
			static std::array<Child, BvhNode::kChildren> Place(std::span<const Child> a_children)
			{
				std::array<Child, BvhNode::kChildren> placed;
				placed.fill({ {}, kNone });
				Bounds all;
				for (const auto& child : a_children)
					all.Add(child.bounds);
				std::uint32_t left = (1u << a_children.size()) - 1;
				while (left) {
					float best = -FLT_MAX;
					std::size_t child = std::countr_zero(left), place = std::ranges::find(placed, kNone, &Child::reference) - placed.begin();
					for (std::size_t i = 0; i < a_children.size(); ++i) {
						if (!(left >> i & 1))
							continue;
						const float3 offset = a_children[i].bounds.min + a_children[i].bounds.max - all.min - all.max;
						for (std::size_t p = 0; p < placed.size(); ++p) {
							const float towards = (p & 1 ? offset.x : -offset.x) + (p & 2 ? offset.y : -offset.y) + (p & 4 ? offset.z : -offset.z);
							if (placed[p].reference == kNone && towards > best) {
								best = towards;
								child = i;
								place = p;
							}
						}
					}
					placed[place] = a_children[child];
					left &= ~(1u << child);
				}
				return placed;
			}

			// Collapses the binary tree into 8-wide nodes by repeatedly replacing the child with the largest area by its
			// children. Sorts the order so that the primitives of a node's leaves are contiguous
			std::vector<BvhNode> Widen()
			{
				std::vector<BvhNode> wide(1);
				std::vector<std::uint32_t> sorted;
				sorted.reserve(order.size());
				std::vector<std::pair<std::uint32_t, std::uint32_t>> stack{ { 0, 0 } };
				while (!stack.empty()) {
					const auto [from, to] = stack.back();
					stack.pop_back();
					std::array<Child, BvhNode::kChildren> children;
					std::size_t count = 0;
					for (std::size_t side = 0; side < 2; ++side) {
						if (nodes[from].children[side] != kNone)
							children[count++] = { nodes[from].bounds[side], nodes[from].children[side] };
					}
					while (count < children.size()) {
						auto largest = count;
						for (std::size_t i = 0; i < count; ++i) {
							if (!(children[i].reference & kLeaf) && (largest == count || children[i].bounds.HalfArea() > children[largest].bounds.HalfArea()))
								largest = i;
						}
						if (largest == count)
							break;
						const auto& opened = nodes[children[largest].reference];
						children[largest] = { opened.bounds[0], opened.children[0] };
						children[count++] = { opened.bounds[1], opened.children[1] };
					}
					const auto placed = Place(std::span(children).first(count));
					auto node = Pack(placed);
					node.firstNode = static_cast<std::uint32_t>(wide.size());
					node.firstLeaf = static_cast<std::uint32_t>(sorted.size());
					for (std::size_t i = 0; i < placed.size(); ++i) {
						const auto reference = placed[i].reference;
						if (reference == kNone)
							continue;
						if (reference & kLeaf) {
							const auto held = ((reference & ~kLeaf) >> kCountShift) + 1;
							const auto first = order.begin() + (reference & kFirstMask);
							node.leaves[i] = static_cast<std::uint8_t>(held | (sorted.size() - node.firstLeaf) << BvhNode::kOffsetShift);
							sorted.insert(sorted.end(), first, first + held);
						} else {
							node.scale |= 1u << (BvhNode::kInnerShift + i);
							stack.push_back({ reference, static_cast<std::uint32_t>(wide.size()) });
							wide.emplace_back();
						}
					}
					wide[to] = node;
				}
				order = std::move(sorted);
				return wide;
			}
		};
	}

	std::vector<BvhNode> BuildInstanceBvh(std::span<const Bounds> a_bounds, std::vector<std::uint32_t>& a_order)
	{
		Builder builder{ a_order, {} };
		if (a_bounds.empty()) {
			builder.nodes.emplace_back();
			return builder.Widen();
		}
		tinybvh::BVH tree;
		tree.c_int = 1000.0f;  // Makes the builder split down to single instances by cost, instead of SplitLeafs doing it blindly
		tree.customUserdata = const_cast<Bounds*>(a_bounds.data());
		tree.Build([](const std::uint32_t a_index, tinybvh::bvhvec3& a_min, tinybvh::bvhvec3& a_max, void* a_data) {
			const auto& b = static_cast<const Bounds*>(a_data)[a_index];
			a_min = { b.min.x, b.min.y, b.min.z };
			a_max = { b.max.x, b.max.y, b.max.z };
		},
			static_cast<std::uint32_t>(a_bounds.size()));
		tree.SplitLeafs(1);
		builder.Take({ tree.bvhNode, tree.usedNodes }, { tree.primIdx, tree.idxCount });
		return builder.Widen();
	}

	std::vector<BvhNode> BuildTriangleBvh(std::span<const float4> a_corners, std::vector<std::uint32_t>& a_order)
	{
		static_assert(sizeof(float4) == sizeof(tinybvh::bvhvec4));
		constexpr std::uint32_t kOptimizations = 6;  // More improve the tree only slightly
		static const bool avx2 = IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE);
		const auto count = static_cast<std::uint32_t>(a_corners.size() / 3);
		Builder builder{ a_order, {} };
		if (avx2) {
			BuildTriangleTreeAvx2(&a_corners.data()->x, count, kOptimizations, BvhNode::kLeafSize, &builder, [](void* a_builder, const void* a_nodes, std::uint32_t a_nodeCount, const std::uint32_t* a_order, std::uint32_t a_orderCount) {
				static_cast<Builder*>(a_builder)->Take({ static_cast<const tinybvh::BVH::BVHNode*>(a_nodes), a_nodeCount }, { a_order, a_orderCount });
			});
		} else {
			tinybvh::BVH tree;
			tree.BuildHQ(reinterpret_cast<const tinybvh::bvhvec4*>(a_corners.data()), count);
			tree.Optimize(kOptimizations);
			tree.SplitLeafs(BvhNode::kLeafSize);
			builder.Take({ tree.bvhNode, tree.usedNodes }, { tree.primIdx, tree.idxCount });
		}
		return builder.Widen();
	}

	std::vector<BvhNode> BuildSortedBvh(std::span<const Bounds> a_bounds, std::vector<std::uint32_t>& a_order)
	{
		constexpr std::uint32_t kWide = BvhNode::kChildren;
		a_order.clear();
		if (a_bounds.empty())
			return { Builder::Pack({}) };
		Bounds centers;
		for (const auto& bounds : a_bounds)
			centers.Add((bounds.min + bounds.max) * 0.5f);
		const auto spread = [](float a_value) {
			auto v = static_cast<std::uint32_t>(std::clamp(a_value, 0.0f, 1.0f) * 1023.0f);
			v = (v | v << 16) & 0x030000FF;
			v = (v | v << 8) & 0x0300F00F;
			v = (v | v << 4) & 0x030C30C3;
			return (v | v << 2) & 0x09249249;
		};
		std::vector<std::uint64_t> keys(a_bounds.size());  // Morton code, then the index
		const float3 size = centers.max - centers.min;
		const float extent = std::max({ size.x, size.y, size.z, 1.0f });
		for (std::uint32_t i = 0; i < keys.size(); ++i) {
			const float3 at = ((a_bounds[i].min + a_bounds[i].max) * 0.5f - centers.min) / extent;
			keys[i] = static_cast<std::uint64_t>(spread(at.x) | spread(at.y) << 1 | spread(at.z) << 2) << 32 | i;
		}
		std::ranges::sort(keys);
		std::vector<Builder::Child> children;
		children.reserve(keys.size());
		for (const auto key : keys) {
			a_order.push_back(static_cast<std::uint32_t>(key));
			children.push_back({ a_bounds[a_order.back()], Builder::kLeaf });
		}
		// Levels from the leaves to the root
		std::vector<std::vector<BvhNode>> levels;
		do {
			const bool leaves = levels.empty();
			auto& level = levels.emplace_back();
			std::vector<Builder::Child> parents;
			for (std::uint32_t first = 0; first < children.size(); first += kWide) {
				const auto held = std::span(children).subspan(first, std::min<std::size_t>(kWide, children.size() - first));
				auto& node = level.emplace_back(Builder::Pack(held));
				auto& parent = parents.emplace_back();
				for (std::uint32_t i = 0; i < held.size(); ++i) {
					parent.bounds.Add(held[i].bounds);
					if (leaves)
						node.leaves[i] = static_cast<std::uint8_t>(1u | i << BvhNode::kOffsetShift);
					else
						node.scale |= 1u << (BvhNode::kInnerShift + i);
				}
				(leaves ? node.firstLeaf : node.firstNode) = first;
			}
			children = std::move(parents);
		} while (children.size() > 1);
		std::vector<BvhNode> nodes;
		for (std::size_t level = levels.size(); level-- > 0;) {
			const auto below = static_cast<std::uint32_t>(nodes.size() + levels[level].size());
			for (auto& node : levels[level]) {
				if (level)
					node.firstNode += below;
				nodes.push_back(node);
			}
		}
		return nodes;
	}

	std::vector<BvhNode> JoinBvhs(std::span<const BvhNode> a_first, std::uint32_t a_firstCount, std::span<const BvhNode> a_second)
	{
		std::array<Builder::Child, 2> roots{};
		std::array trees{ a_first, a_second };
		for (std::size_t tree = 0; tree < trees.size(); ++tree) {
			const auto& root = trees[tree].front();
			if (!(root.scale >> BvhNode::kInnerShift) && std::ranges::none_of(root.leaves, [](std::uint8_t a_leaf) { return a_leaf != 0; }))
				continue;  // Empty
			auto& bounds = roots[tree].bounds;
			for (int axis = 0; axis < 3; ++axis) {
				const float step = std::bit_cast<float>((root.scale >> (8 * axis) & 0xFFu) << 23);
				std::uint8_t most = 0;
				for (const auto& four : root.high)
					most = std::max(most, *std::ranges::max_element(four[axis]));
				(&bounds.min.x)[axis] = (&root.origin.x)[axis];
				(&bounds.max.x)[axis] = (&root.origin.x)[axis] + step * most;
			}
		}
		std::vector<BvhNode> joined;
		joined.reserve(1 + a_first.size() + a_second.size());
		joined.push_back(Builder::Pack(roots));
		joined[0].firstNode = 1;
		joined[0].scale |= 3u << BvhNode::kInnerShift;
		// Children must be contiguous: both roots, then the rest of each tree
		joined.push_back(a_first.front());
		joined.push_back(a_second.front());
		joined.insert(joined.end(), a_first.begin() + 1, a_first.end());
		joined.insert(joined.end(), a_second.begin() + 1, a_second.end());
		const auto move = [](BvhNode& a_node, std::size_t a_nodes, std::uint32_t a_leaves) {
			a_node.firstNode += static_cast<std::uint32_t>(a_nodes);
			a_node.firstLeaf += a_leaves;
		};
		move(joined[1], 2, 0);
		move(joined[2], 1 + a_first.size(), a_firstCount);
		for (std::size_t i = 3; i < joined.size(); ++i) {
			const bool first = i < 2 + a_first.size();
			move(joined[i], first ? 2 : 1 + a_first.size(), first ? 0 : a_firstCount);
		}
		return joined;
	}

	std::uint64_t MeshSource::ContentHash() const
	{
		std::uint64_t hash = descriptor * 0x9E3779B97F4A7C15ull ^ (static_cast<std::uint64_t>(vertexCount) << 32 | triangleCount);
		const auto mix = [&](const std::uint8_t* a_data, std::size_t a_size) {
			for (std::size_t i = 0; i < a_size; i += 8) {
				std::uint64_t word = 0;
				std::memcpy(&word, a_data + i, std::min<std::size_t>(8, a_size - i));
				hash = std::rotl(hash ^ word * 0xC2B2AE3D27D4EB4Full, 31) * 0x9E3779B97F4A7C15ull;
			}
		};
		mix(vertices, static_cast<std::size_t>(Stride()) * vertexCount);
		mix(reinterpret_cast<const std::uint8_t*>(indices), static_cast<std::size_t>(triangleCount) * 6);
		if (positions)
			mix(reinterpret_cast<const std::uint8_t*>(positions), sizeof(float4) * vertexCount);
		if (skinned)
			hash = ~hash;
		return hash ^ (hash >> 32);
	}

	namespace
	{
		// Sorts the nodes so that each level of the tree is contiguous. Returns the first node of each level and the node count
		std::vector<std::uint32_t> SortByLevel(std::vector<BvhNode>& a_nodes)
		{
			std::vector<BvhNode> sorted{ a_nodes.front() };
			sorted.reserve(a_nodes.size());
			std::vector<std::uint32_t> levels{ 0 };
			while (levels.back() < sorted.size()) {
				const auto end = static_cast<std::uint32_t>(sorted.size());
				for (auto i = levels.back(); i < end; ++i) {
					const auto from = sorted[i].firstNode;
					sorted[i].firstNode = static_cast<std::uint32_t>(sorted.size());
					for (int child = 0; child < std::popcount(sorted[i].scale >> BvhNode::kInnerShift); ++child)
						sorted.push_back(a_nodes[from + child]);
				}
				levels.push_back(end);
			}
			a_nodes = std::move(sorted);
			return levels;
		}

		// Reduces the triangle count where the error stays small. The remaining triangles use the original vertices
		void Simplify(std::vector<std::uint32_t>& a_indices, std::span<const float3> a_positions, std::span<const BakeVertex> a_vertices, std::span<const SkinVertex> a_skin)
		{
			constexpr std::size_t kFewest = 32 * 3;  // Indices. Smaller meshes are left as they are
			constexpr float kShare = 0.25f;          // Target share of triangles, if the errors allow it
			constexpr float kError = 3.0f;           // Units
			constexpr float kSkinnedError = 1.0f;    // Units. Reflections show characters directly, the probes only see the rest
			constexpr float kRelativeError = 0.03f;  // Relative to the mesh size, to preserve small objects
			constexpr float kColorError = 0.01f;     // Allowed change of vertex colours and terrain texture weights. Strict, as thin strips have little area to weight them by
			if (a_indices.size() < kFewest)
				return;
			const auto* positions = &a_positions.front().x;
			const float scale = meshopt_simplifyScale(positions, a_positions.size(), sizeof(float3));
			if (!(scale > 0.0f) || !std::isfinite(scale))
				return;
			const auto target = static_cast<std::size_t>(static_cast<float>(a_indices.size() / 3) * kShare) * 3;
			const float error = std::min((a_skin.empty() ? kError : kSkinnedError) / scale, kRelativeError);
			// Vertex colour (3) and terrain texture weights (6)
			using Looks = std::array<float, 9>;
			std::vector<Looks> looks(a_vertices.size());
			for (std::size_t i = 0; i < looks.size(); ++i) {
				const auto part = [](std::uint32_t a_packed, std::size_t a_index) { return static_cast<float>(a_packed >> (8 * a_index) & 0xFF) / 255.0f; };
				for (std::size_t j = 0; j < 3; ++j)
					looks[i][j] = part(a_vertices[i].color, j);
				for (std::size_t j = 0; j < 6; ++j)
					looks[i][3 + j] = part(a_vertices[i].landWeights[j / 4], j % 4);
			}
			Looks weights;
			weights.fill(error / kColorError);
			// Vertices that several bones share stay, as the rest pose does not show how they bend
			constexpr float kSingleBone = 0.9f;  // Largest weight of a vertex that moves with one bone
			std::vector<unsigned char> locked(a_skin.size());
			for (std::size_t i = 0; i < locked.size(); ++i)
				locked[i] = std::ranges::none_of(a_skin[i].weights, [](std::uint16_t a_weight) { return DirectX::PackedVector::XMConvertHalfToFloat(a_weight) > kSingleBone; });
			std::vector<std::uint32_t> simplified(a_indices.size());
			simplified.resize(meshopt_simplifyWithAttributes(simplified.data(), a_indices.data(), a_indices.size(), positions, a_positions.size(), sizeof(float3),
				looks.front().data(), sizeof(Looks), weights.data(), weights.size(), locked.empty() ? nullptr : locked.data(), target, error, 0, nullptr));
			if (!simplified.empty())
				a_indices = std::move(simplified);
		}
	}

	std::unique_ptr<MeshData> BuildMesh(const MeshSource& a_source)
	{
		using Vertex = RE::BSGraphics::Vertex;
		RE::BSGraphics::VertexDesc description;
		static_assert(sizeof(description) == sizeof(a_source.descriptor));
		std::memcpy(&description, &a_source.descriptor, sizeof(description));
		const auto stride = a_source.Stride();
		const bool hasUv = description.HasFlag(Vertex::VF_UV);
		const bool hasNormal = description.HasFlag(Vertex::VF_NORMAL);
		const bool hasColor = description.HasFlag(Vertex::VF_COLORS);
		const bool hasLand = description.HasFlag(Vertex::VF_LANDDATA);
		const auto uvOffset = description.GetAttributeOffset(Vertex::VA_TEXCOORD0);
		const auto normalOffset = description.GetAttributeOffset(Vertex::VA_NORMAL);
		const auto colorOffset = description.GetAttributeOffset(Vertex::VA_COLOR);
		const auto landOffset = description.GetAttributeOffset(Vertex::VA_LANDDATA);
		const auto skinOffset = description.GetAttributeOffset(Vertex::VA_SKINNING);
		if (stride < 12 && !a_source.positions)
			return nullptr;
		if (a_source.skinned && (!description.HasFlag(Vertex::VF_SKINNED) || skinOffset + sizeof(SkinVertex) > stride))
			return nullptr;

		auto mesh = std::make_unique<MeshData>();
		std::vector<float3> positions(a_source.vertexCount), normals(a_source.vertexCount);
		std::vector<float2> uvs(a_source.vertexCount);
		std::vector<SkinVertex> skin(a_source.skinned ? a_source.vertexCount : 0);
		mesh->vertices.resize(a_source.vertexCount);
		for (std::uint32_t i = 0; i < a_source.vertexCount; ++i) {
			const auto* vertex = a_source.vertices + static_cast<std::size_t>(i) * stride;
			std::memcpy(&positions[i], a_source.positions ? reinterpret_cast<const std::uint8_t*>(a_source.positions + i) : vertex, sizeof(float3));
			auto& bake = mesh->vertices[i];
			bake = { 0, 0xFFFFFFFFu, { 0x000000FFu, 0 } };
			if (hasUv && uvOffset + 4 <= stride) {
				std::memcpy(&bake.uv, vertex + uvOffset, 4);
				uvs[i] = { DirectX::PackedVector::XMConvertHalfToFloat(static_cast<std::uint16_t>(bake.uv)),
					DirectX::PackedVector::XMConvertHalfToFloat(static_cast<std::uint16_t>(bake.uv >> 16)) };
			}
			if (hasNormal && normalOffset + 4 <= stride) {
				const auto* n = vertex + normalOffset;
				normals[i] = { n[0] / 127.5f - 1.0f, n[1] / 127.5f - 1.0f, n[2] / 127.5f - 1.0f };
			}
			if (hasColor && colorOffset + 4 <= stride)
				std::memcpy(&bake.color, vertex + colorOffset, 4);
			if (hasLand && landOffset + 8 <= stride)
				std::memcpy(bake.landWeights, vertex + landOffset, 8);
			if (a_source.skinned)
				std::memcpy(&skin[i], vertex + skinOffset, sizeof(SkinVertex));
		}

		struct Face
		{
			std::array<std::uint32_t, 3> v;
		};
		std::vector<Face> faces;
		std::vector<float4> corners;
		std::vector<std::uint32_t> kept;
		kept.reserve(static_cast<std::size_t>(a_source.triangleCount) * 3);
		for (std::uint32_t t = 0; t < a_source.triangleCount; ++t) {
			const auto corner = std::span(a_source.indices, static_cast<std::size_t>(a_source.triangleCount) * 3).subspan(static_cast<std::size_t>(t) * 3, 3);
			if (std::ranges::all_of(corner, [&](std::uint16_t a_index) { return a_index < a_source.vertexCount && std::isfinite(positions[a_index].LengthSquared()); }))
				kept.insert(kept.end(), corner.begin(), corner.end());
		}
		Simplify(kept, positions, mesh->vertices, skin);
		faces.reserve(kept.size() / 3);
		corners.reserve(kept.size());
		float facing = 0.0f;
		double uvLength = 0.0;
		for (std::size_t t = 0; t < kept.size(); t += 3) {
			const Face face{ { kept[t], kept[t + 1], kept[t + 2] } };
			const auto &a = positions[face.v[0]], &b = positions[face.v[1]], &c = positions[face.v[2]];
			const float3 cross = (b - a).Cross(c - a);
			const float area = cross.LengthSquared();
			if (!std::isfinite(area) || !(area > 0.0f))
				continue;
			const float3 normal = normals[face.v[0]] + normals[face.v[1]] + normals[face.v[2]];
			facing += cross.Dot(normal);
			const float2 du = uvs[face.v[1]] - uvs[face.v[0]], dv = uvs[face.v[2]] - uvs[face.v[0]];
			const float uvArea = std::abs(du.x * dv.y - du.y * dv.x);
			if (std::isfinite(uvArea))
				uvLength += std::sqrt(uvArea);
			faces.push_back(face);
			for (const auto& corner : { a, b, c }) {
				corners.push_back({ corner.x, corner.y, corner.z, 0.0f });
				mesh->bounds.Add(corner);
			}
		}
		if (faces.empty())
			return nullptr;
		mesh->uvDensity = static_cast<float>(uvLength / static_cast<double>(faces.size()));

		std::vector<std::uint32_t> order;
		mesh->nodes = BuildTriangleBvh(corners, order);
		if (a_source.skinned) {
			mesh->levels = SortByLevel(mesh->nodes);
			std::map<std::uint32_t, Bounds> reach;
			for (const auto& face : faces) {
				for (const auto corner : face.v) {
					const auto& vertex = skin[corner];
					for (std::size_t i = 0; i < std::size(vertex.weights); ++i) {
						if (vertex.weights[i])
							reach[vertex.bones[i]].Add(positions[corner]);
					}
				}
			}
			for (const auto& [bone, bounds] : reach)
				mesh->bones.push_back({ bone, bounds });
			mesh->skin = std::move(skin);
		}
		if (mesh->nodes.size() > BvhNode::kMostPlaces)
			return nullptr;
		mesh->triangles.reserve(order.size());
		for (const auto index : order) {
			auto v = faces[index].v;
			if (facing < 0.0f)
				std::swap(v[1], v[2]);
			const auto& a = positions[v[0]];
			mesh->triangles.push_back({ a, positions[v[1]] - a, positions[v[2]] - a, v[0] | v[1] << 16, v[2] });
		}
		return mesh;
	}

	Workers::Workers(std::uint32_t a_threads)
	{
		for (std::uint32_t i = 0; i < a_threads; ++i)
			threads.emplace_back([this](std::stop_token a_stop) { Run(a_stop); });
	}

	Workers::~Workers()
	{
		for (auto& thread : threads)
			thread.request_stop();
		wake.notify_all();
	}

	void Workers::Push(std::function<void()> a_job)
	{
		{
			std::lock_guard lock(mutex);
			jobs.push_back(std::move(a_job));
		}
		wake.notify_one();
	}

	void Workers::Run(std::stop_token a_stop)
	{
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		SetThreadDescription(GetCurrentThread(), L"RTGI Scene");
		while (true) {
			std::function<void()> job;
			{
				std::unique_lock lock(mutex);
				if (!wake.wait(lock, a_stop, [this] { return !jobs.empty(); }))
					return;
				job = std::move(jobs.front());
				jobs.pop_front();
			}
			job();
		}
	}

	BufferPool::BufferPool(const char* a_name, std::uint32_t a_stride, std::uint32_t a_capacity, bool a_unordered) :
		name(a_name), stride(a_stride), capacity(a_capacity), unordered(a_unordered)
	{
		buffer = Create(capacity);
		freeRanges[0] = capacity;
	}

	std::unique_ptr<Buffer> BufferPool::Create(std::uint32_t a_capacity) const
	{
		D3D11_BUFFER_DESC desc{};
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (unordered ? D3D11_BIND_UNORDERED_ACCESS : 0u);
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = stride;
		desc.ByteWidth = stride * a_capacity;
		auto result = std::make_unique<Buffer>(desc, nullptr, name.c_str());
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = a_capacity;
		result->CreateSRV(srv);
		if (unordered) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uav.Buffer.NumElements = a_capacity;
			result->CreateUAV(uav);
		}
		return result;
	}

	void BufferPool::Grow(std::uint32_t a_needed)
	{
		const auto larger = std::max(capacity + capacity / 2, capacity + a_needed);
		logger::info("[RTGI] {} grows from {} to {} elements", name, capacity, larger);
		auto next = Create(larger);
		const D3D11_BOX box{ 0, 0, 0, capacity * stride, 1, 1 };
		globals::d3d::context->CopySubresourceRegion(next->resource.get(), 0, 0, 0, 0, buffer->resource.get(), 0, &box);
		buffer = std::move(next);
		const auto first = capacity;
		capacity = larger;
		used += larger - first;
		Free(first, larger - first);
	}

	std::uint32_t BufferPool::Allocate(std::uint32_t a_count)
	{
		while (true) {
			for (auto it = freeRanges.begin(); it != freeRanges.end(); ++it) {
				if (it->second < a_count)
					continue;
				const auto first = it->first;
				const auto left = it->second - a_count;
				freeRanges.erase(it);
				if (left)
					freeRanges[first + a_count] = left;
				used += a_count;
				return first;
			}
			Grow(a_count);
		}
	}

	void BufferPool::Free(std::uint32_t a_first, std::uint32_t a_count)
	{
		if (!a_count)
			return;
		used -= a_count;
		auto next = freeRanges.lower_bound(a_first);
		if (next != freeRanges.end() && a_first + a_count == next->first) {
			a_count += next->second;
			next = freeRanges.erase(next);
		}
		if (next != freeRanges.begin()) {
			const auto previous = std::prev(next);
			if (previous->first + previous->second == a_first) {
				previous->second += a_count;
				return;
			}
		}
		freeRanges[a_first] = a_count;
	}

	void BufferPool::Upload(std::uint32_t a_first, const void* a_data, std::uint32_t a_count)
	{
		if (!a_count)
			return;
		const D3D11_BOX box{ a_first * stride, 0, 0, (a_first + a_count) * stride, 1, 1 };
		globals::d3d::context->UpdateSubresource(buffer->resource.get(), 0, &box, a_data, 0, 0);
	}
}
