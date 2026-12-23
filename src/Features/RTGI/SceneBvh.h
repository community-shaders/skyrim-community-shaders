#pragma once

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <span>
#include <thread>

namespace RTGIScene
{
	/** @brief A node holds the bounds of its two children. A child is a node index, or a leaf when kLeaf is set. */
	struct BvhNode
	{
		static constexpr std::uint32_t kLeaf = 0x80000000u;
		static constexpr std::uint32_t kCountShift = 28;  ///< Bottom level leaves: triangles less one, above the first one's index
		static constexpr std::uint32_t kFirstMask = (1u << kCountShift) - 1;

		float3 min0;
		std::uint32_t child0;
		float3 max0;
		std::uint32_t child1;
		float3 min1;
		std::uint32_t pad0;
		float3 max1;
		std::uint32_t pad1;
	};
	static_assert(sizeof(BvhNode) == 64);

	/** @brief A triangle in mesh space, its front the side its vertex normals point to. */
	struct BvhTriangle
	{
		float3 v0;
		float3 e1;
		float3 e2;
		std::uint32_t vertices01;
		std::uint32_t vertex2;
	};
	static_assert(sizeof(BvhTriangle) == 44);

	/** @brief What the colour bake reads of a vertex. */
	struct BakeVertex
	{
		std::uint32_t uv;  ///< Two half floats, as the mesh stores them
		std::uint32_t color;
		std::uint32_t landWeights[2];
	};
	static_assert(sizeof(BakeVertex) == 16);

	/** @brief One placed mesh, as the top level refers to it. */
	struct BvhInstance
	{
		float4 worldToObject[3];
		std::uint32_t firstNode;
		std::uint32_t firstTriangle;
		std::uint32_t firstColor;
		std::uint32_t flags;
	};
	static_assert(sizeof(BvhInstance) == 64);

	enum InstanceFlags : std::uint32_t
	{
		kInstanceAlphaTested = 1u << 0,
		kInstanceDistantTerrain = 1u << 1,  ///< Ignored where the loaded cells lie
		kInstanceSnow = 1u << 2,            ///< Projected snow covers what faces up
	};

	struct Bounds
	{
		float3 min{ FLT_MAX, FLT_MAX, FLT_MAX };
		float3 max{ -FLT_MAX, -FLT_MAX, -FLT_MAX };

		void Add(const float3& a_point);
		void Add(const Bounds& a_other);
		bool Empty() const { return min.x > max.x; }
		float HalfArea() const;
	};

	/**
	 * @brief Builds a hierarchy by binned surface area heuristic.
	 * @param a_bounds The primitives' bounds.
	 * @param a_leafSize Most primitives in a leaf.
	 * @param a_order Receives the primitives' order in the leaves.
	 * @param a_encodeLeaf Makes a leaf's child reference from its first place in the order and its count.
	 */
	std::vector<BvhNode> BuildBvh(std::span<const Bounds> a_bounds, std::uint32_t a_leafSize, std::vector<std::uint32_t>& a_order,
		std::uint32_t (*a_encodeLeaf)(std::uint32_t a_first, std::uint32_t a_count));

	/** @brief A mesh ready for upload. */
	struct MeshData
	{
		std::vector<BvhNode> nodes;
		std::vector<BvhTriangle> triangles;
		std::vector<BakeVertex> vertices;
		Bounds bounds;
		float uvDensity = 1.0f;  ///< Mean texture coordinate length across a triangle
		std::uint64_t contentHash = 0;
	};

	/** @brief The engine's own copy of a mesh's vertices and indices. */
	struct MeshSource
	{
		const std::uint8_t* vertices = nullptr;
		const std::uint16_t* indices = nullptr;
		std::uint64_t descriptor = 0;
		std::uint32_t vertexCount = 0;
		std::uint32_t triangleCount = 0;

		std::uint32_t Stride() const { return static_cast<std::uint32_t>(descriptor & 0xF) * 4; }
		std::uint64_t ContentHash() const;
	};

	/** @brief Decodes a mesh and builds its hierarchy. Returns null for one with no usable triangle. */
	std::unique_ptr<MeshData> BuildMesh(const MeshSource& a_source);

	/** @brief Runs jobs on a few low priority threads. */
	class Workers
	{
	public:
		explicit Workers(std::uint32_t a_threads);
		~Workers();
		void Push(std::function<void()> a_job);

	private:
		void Run(std::stop_token a_stop);

		std::mutex mutex;
		std::condition_variable_any wake;
		std::deque<std::function<void()>> jobs;
		std::vector<std::jthread> threads;
	};

	/** @brief A GPU buffer handed out in ranges of elements. It grows by copying itself into a larger one. */
	class BufferPool
	{
	public:
		BufferPool(const char* a_name, std::uint32_t a_stride, std::uint32_t a_capacity, bool a_unordered);

		std::uint32_t Allocate(std::uint32_t a_count);
		void Free(std::uint32_t a_first, std::uint32_t a_count);
		void Upload(std::uint32_t a_first, const void* a_data, std::uint32_t a_count);
		ID3D11ShaderResourceView* SRV() const { return buffer->srv.get(); }
		ID3D11UnorderedAccessView* UAV() const { return buffer->uav.get(); }
		std::uint32_t Used() const { return used; }
		std::uint64_t Bytes() const { return static_cast<std::uint64_t>(capacity) * stride; }

	private:
		std::unique_ptr<Buffer> Create(std::uint32_t a_capacity) const;
		void Grow(std::uint32_t a_needed);

		std::string name;
		std::uint32_t stride;
		std::uint32_t capacity;
		bool unordered;
		std::uint32_t used = 0;
		std::map<std::uint32_t, std::uint32_t> freeRanges;  ///< First element to count
		std::unique_ptr<Buffer> buffer;
	};
}
