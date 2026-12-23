#include "SceneBvh.h"

#include "Utils/D3D.h"

#include <DirectXPackedVector.h>
#include <numeric>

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
		constexpr std::uint32_t kBins = 16;

		struct Builder
		{
			std::span<const Bounds> bounds;
			std::uint32_t leafSize;
			std::vector<std::uint32_t>& order;
			std::uint32_t (*encodeLeaf)(std::uint32_t, std::uint32_t);
			std::vector<BvhNode> nodes;

			Bounds RangeBounds(std::uint32_t a_first, std::uint32_t a_count) const
			{
				Bounds result;
				for (std::uint32_t i = a_first; i < a_first + a_count; ++i)
					result.Add(bounds[order[i]]);
				return result;
			}

			static float Axis(const float3& a_value, int a_axis) { return (&a_value.x)[a_axis]; }

			// Splits a range where the surface area heuristic is least, or in the middle when no split separates it
			std::uint32_t Split(std::uint32_t a_first, std::uint32_t a_count)
			{
				Bounds centers;
				for (std::uint32_t i = a_first; i < a_first + a_count; ++i) {
					const auto& b = bounds[order[i]];
					centers.Add((b.min + b.max) * 0.5f);
				}
				float bestCost = FLT_MAX;
				int bestAxis = -1;
				std::uint32_t bestBin = 0;
				for (int axis = 0; axis < 3; ++axis) {
					const float low = Axis(centers.min, axis);
					const float extent = Axis(centers.max, axis) - low;
					if (!(extent > 0.0f))
						continue;
					const float scale = kBins / extent;
					std::array<Bounds, kBins> bins;
					std::array<std::uint32_t, kBins> counts{};
					for (std::uint32_t i = a_first; i < a_first + a_count; ++i) {
						const auto& b = bounds[order[i]];
						const auto bin = std::min(static_cast<std::uint32_t>((Axis(b.min + b.max, axis) * 0.5f - low) * scale), kBins - 1);
						bins[bin].Add(b);
						++counts[bin];
					}
					std::array<float, kBins> rightCost{};
					Bounds right;
					std::uint32_t rightCount = 0;
					for (std::uint32_t bin = kBins - 1; bin > 0; --bin) {
						right.Add(bins[bin]);
						rightCount += counts[bin];
						rightCost[bin] = right.HalfArea() * rightCount;
					}
					Bounds left;
					std::uint32_t leftCount = 0;
					for (std::uint32_t bin = 1; bin < kBins; ++bin) {
						left.Add(bins[bin - 1]);
						leftCount += counts[bin - 1];
						const float cost = left.HalfArea() * leftCount + rightCost[bin];
						if (leftCount && leftCount < a_count && cost < bestCost) {
							bestCost = cost;
							bestAxis = axis;
							bestBin = bin;
						}
					}
				}
				if (bestAxis >= 0) {
					const float low = Axis(centers.min, bestAxis);
					const float scale = kBins / (Axis(centers.max, bestAxis) - low);
					const auto begin = order.begin() + a_first;
					const auto middle = std::partition(begin, begin + a_count, [&](std::uint32_t a_index) {
						const auto& b = bounds[a_index];
						return std::min(static_cast<std::uint32_t>((Axis(b.min + b.max, bestAxis) * 0.5f - low) * scale), kBins - 1) < bestBin;
					});
					const auto count = static_cast<std::uint32_t>(middle - begin);
					if (count && count < a_count)
						return count;
				}
				return a_count / 2;
			}

			struct Pending
			{
				std::uint32_t first, count, node;
				bool second;
				std::uint32_t depth;
			};

			void Build()
			{
				const auto count = static_cast<std::uint32_t>(bounds.size());
				nodes.reserve(count);
				const auto addNode = [&] {
					BvhNode node{};
					// A child not there is a point no ray comes to
					constexpr float kNowhere = 1e30f;
					node.min0 = node.min1 = node.max0 = node.max1 = { kNowhere, kNowhere, kNowhere };
					node.child0 = node.child1 = BvhNode::kLeaf;
					nodes.push_back(node);
					return static_cast<std::uint32_t>(nodes.size() - 1);
				};
				const auto root = addNode();
				if (!count)
					return;
				std::vector<Pending> stack;
				const auto place = [&](const Pending& a_range) {
					const auto rangeBounds = RangeBounds(a_range.first, a_range.count);
					std::uint32_t child;
					if (a_range.count <= leafSize) {
						child = encodeLeaf(a_range.first, a_range.count);
					} else {
						child = addNode();
						stack.push_back({ a_range.first, a_range.count, child, false, a_range.depth });
					}
					auto& node = nodes[a_range.node];
					(a_range.second ? node.min1 : node.min0) = rangeBounds.min;
					(a_range.second ? node.max1 : node.max0) = rangeBounds.max;
					(a_range.second ? node.child1 : node.child0) = child;
				};
				if (count <= leafSize) {
					place({ 0, count, root, false, 0 });
					return;
				}
				stack.push_back({ 0, count, root, false, 0 });
				while (!stack.empty()) {
					const auto range = stack.back();
					stack.pop_back();
					// Halving from this depth on keeps the tree within the shader's stack
					constexpr std::uint32_t kMaxHeuristicDepth = 24;
					const auto left = range.depth < kMaxHeuristicDepth ? Split(range.first, range.count) : range.count / 2;
					place({ range.first, left, range.node, false, range.depth + 1 });
					place({ range.first + left, range.count - left, range.node, true, range.depth + 1 });
				}
			}
		};
	}

	std::vector<BvhNode> BuildBvh(std::span<const Bounds> a_bounds, std::uint32_t a_leafSize, std::vector<std::uint32_t>& a_order,
		std::uint32_t (*a_encodeLeaf)(std::uint32_t, std::uint32_t))
	{
		a_order.resize(a_bounds.size());
		std::iota(a_order.begin(), a_order.end(), 0u);
		Builder builder{ a_bounds, a_leafSize, a_order, a_encodeLeaf, {} };
		builder.Build();
		return std::move(builder.nodes);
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
		return hash ^ (hash >> 32);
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
		if (stride < 12)
			return nullptr;

		auto mesh = std::make_unique<MeshData>();
		std::vector<float3> positions(a_source.vertexCount), normals(a_source.vertexCount);
		std::vector<float2> uvs(a_source.vertexCount);
		mesh->vertices.resize(a_source.vertexCount);
		for (std::uint32_t i = 0; i < a_source.vertexCount; ++i) {
			const auto* vertex = a_source.vertices + static_cast<std::size_t>(i) * stride;
			std::memcpy(&positions[i], vertex, sizeof(float3));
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
		}

		struct Face
		{
			std::array<std::uint32_t, 3> v;
		};
		std::vector<Face> faces;
		std::vector<Bounds> faceBounds;
		faces.reserve(a_source.triangleCount);
		faceBounds.reserve(a_source.triangleCount);
		float facing = 0.0f;
		double uvLength = 0.0;
		for (std::uint32_t t = 0; t < a_source.triangleCount; ++t) {
			const Face face{ { a_source.indices[t * 3], a_source.indices[t * 3 + 1], a_source.indices[t * 3 + 2] } };
			if (std::ranges::any_of(face.v, [&](std::uint32_t a_index) { return a_index >= a_source.vertexCount; }))
				continue;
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
			Bounds box;
			box.Add(a);
			box.Add(b);
			box.Add(c);
			faces.push_back(face);
			faceBounds.push_back(box);
			mesh->bounds.Add(box);
		}
		if (faces.empty())
			return nullptr;
		mesh->uvDensity = static_cast<float>(uvLength / static_cast<double>(faces.size()));

		std::vector<std::uint32_t> order;
		constexpr std::uint32_t kLeafTriangles = 4;
		mesh->nodes = BuildBvh(faceBounds, kLeafTriangles, order, [](std::uint32_t a_first, std::uint32_t a_count) {
			return BvhNode::kLeaf | (a_count - 1) << BvhNode::kCountShift | a_first;
		});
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
