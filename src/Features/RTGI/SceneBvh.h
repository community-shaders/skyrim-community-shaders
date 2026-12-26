#pragma once

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <span>
#include <thread>

namespace RTGIScene
{
	/** @brief A node holds the bounds of up to eight children, in steps of a power of two from its own corner. A child
	 *  has the place of the corner of the node it is towards, a bit an axis.
	 *  Those that are nodes follow each other from firstNode, and what the leaves hold does from firstLeaf. */
	struct BvhNode
	{
		static constexpr std::uint32_t kChildren = 8;
		static constexpr std::uint32_t kLeafSize = 4;           ///< At most: a node's leaves reach 32 places
		static constexpr std::uint32_t kMostPlaces = 1u << 16;  ///< Nodes of a tree, or instances: rays keep where to go next in 16 bits
		static constexpr std::uint32_t kInnerShift = 24;
		static constexpr std::uint32_t kOffsetShift = 3;

		float3 origin;
		std::uint32_t scale;  ///< The steps' exponents, 8 bits each, and from kInnerShift on which children are nodes
		std::uint32_t firstNode;
		std::uint32_t firstLeaf;
		std::uint8_t leaves[kChildren];  ///< How many primitives, and from kOffsetShift on how far after firstLeaf
		std::uint8_t low[2][3][4];       ///< By four children, axis and child
		std::uint8_t high[2][3][4];
	};
	static_assert(sizeof(BvhNode) == 80);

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
		kInstanceSnow = 1u << 1,        ///< Projected snow covers what faces up. How far up is in the bits from the shifts below on, and its colour
		kInstanceWater = 1u << 2,       ///< What lies beneath shows through. How much of it is in the bits from the shifts below on
		kInstanceGlows = 1u << 3,       ///< From kGlowPlaceShift on: its place among the glow colours
		kInstanceGlowAlone = 1u << 4,   ///< Its glow does not take on its colour
		kInstanceEffect = 1u << 5,      ///< It only adds light, by its place among the glow colours
		kInstanceSnowWhole = 1u << 15,  ///< Of snow: the mesh does not say where it lies
	};

	constexpr std::uint32_t kWaterRangeShift = 6, kWaterPowerShift = 11, kWaterDepthShift = 16;
	constexpr std::uint32_t kGlowPlaceShift = 16;
	constexpr std::uint32_t kSnowSteepShift = 6, kSnowColorShift = 16;  ///< A glow takes the place of the colour

	struct Bounds
	{
		float3 min{ FLT_MAX, FLT_MAX, FLT_MAX };
		float3 max{ -FLT_MAX, -FLT_MAX, -FLT_MAX };

		void Add(const float3& a_point);
		void Add(const Bounds& a_other);
		bool Empty() const { return min.x > max.x; }
		float HalfArea() const;
	};

	/** @brief A tree over instances by their bounds, with one in each leaf. a_order receives them in the leaves' order. */
	std::vector<BvhNode> BuildInstanceBvh(std::span<const Bounds> a_bounds, std::vector<std::uint32_t>& a_order);

	/** @brief A tree over triangles, three corners each. a_order receives them in the leaves' order: some more than once,
	 *  where the parts of a long one lie in several leaves. */
	std::vector<BvhNode> BuildTriangleBvh(std::span<const float4> a_corners, std::vector<std::uint32_t>& a_order);

	/** @brief One tree over two. What the second one's leaves hold comes after the a_firstCount that the first one's do. */
	std::vector<BvhNode> JoinBvhs(std::span<const BvhNode> a_first, std::uint32_t a_firstCount, std::span<const BvhNode> a_second);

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
