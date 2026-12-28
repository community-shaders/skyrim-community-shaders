#pragma once

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <span>
#include <thread>

namespace RTGIScene
{
	/** @brief An 8-wide BVH node. Child bounds are quantized to 8 bits, relative to origin with a power of two step per axis.
	 *  BuildInstanceBvh and BuildTriangleBvh put a child into the slot of the node corner it is closest to, one bit per axis,
	 *  so that rays visit the children roughly front to back. The other trees do not sort their slots.
	 *  Inner children are contiguous from firstNode, the primitives of leaf children from firstLeaf. */
	struct BvhNode
	{
		static constexpr std::uint32_t kChildren = 8;
		static constexpr std::uint32_t kLeafSize = 4;           ///< Maximum primitives per leaf, as leaves store a 5 bit offset
		static constexpr std::uint32_t kMostPlaces = 1u << 16;  ///< Maximum nodes of a tree, or instances, as the traversal stack uses 16 bit indices
		static constexpr std::uint32_t kInnerShift = 24;
		static constexpr std::uint32_t kOffsetShift = 3;

		float3 origin;
		std::uint32_t scale;  ///< Three 8 bit float exponents of the steps, then the mask of inner children from kInnerShift
		std::uint32_t firstNode;
		std::uint32_t firstLeaf;
		std::uint8_t leaves[kChildren];  ///< Primitive count | offset from firstLeaf << kOffsetShift
		std::uint8_t low[2][3][4];       ///< [child / 4][axis][child % 4]
		std::uint8_t high[2][3][4];
	};
	static_assert(sizeof(BvhNode) == 80);

	/** @brief A triangle in mesh space, wound so that its geometric normal agrees with the vertex normals. */
	struct BvhTriangle
	{
		float3 v0;
		float3 e1;
		float3 e2;
		std::uint32_t vertices01;
		std::uint32_t vertex2;
	};
	static_assert(sizeof(BvhTriangle) == 44);

	/** @brief Vertex attributes that the bake reads. */
	struct BakeVertex
	{
		std::uint32_t uv;  ///< Two half floats, as the mesh stores them
		std::uint32_t color;
		std::uint32_t landWeights[2];
		std::uint32_t normal;  ///< Unsigned bytes, 0 without one
	};
	static_assert(sizeof(BakeVertex) == 20);

	/** @brief A mesh instance in the top level. */
	struct BvhInstance
	{
		static constexpr std::uint32_t kRoomShift = 24;                   ///< No buffer holds 2^24 nodes, which are 1.3 GB
		static constexpr std::uint32_t kRooms = 1u << (32 - kRoomShift);  ///< Including 0, which means none

		float4 worldToObject[3];
		std::uint32_t firstNode;  ///< And from kRoomShift the room of the object, see SceneTracker::Rooms
		std::uint32_t firstTriangle;
		std::uint32_t firstSample;
		std::uint32_t flags;
	};
	static_assert(sizeof(BvhInstance) == 64);

	/** @brief Mirrors INSTANCE_* in Bvh.hlsli */
	enum InstanceFlags : std::uint32_t
	{
		kInstanceHollow = 1u << 0,      ///< Alpha tested or two-sided: it has no inside, and rays test its coverage
		kInstanceSnow = 1u << 1,        ///< Projected snow. Its cosine and colour are stored from kSnowSteepShift and kSnowColorShift
		kInstanceWater = 1u << 2,       ///< Water. Its fog is stored from kWaterRangeShift, kWaterPowerShift and kWaterDepthShift
		kInstanceGlows = 1u << 3,       ///< Emissive. Its index in the glow colours is stored from kGlowPlaceShift
		kInstanceGlowAlone = 1u << 4,   ///< The emission is not multiplied by the albedo
		kInstanceEffect = 1u << 5,      ///< Unlit effect that only emits. Its glow index is stored from kGlowPlaceShift
		kInstanceOneSided = 1u << 6,    ///< The game does not draw its back faces. Only in the dynamic BVH, whose instances have no snow
		kInstancePane = 1u << 7,        ///< Window that lets the sun in: shadow rays pass it. Not on instances with snow
		kInstanceSnowWhole = 1u << 15,  ///< Snow is not masked by vertex alpha
	};

	constexpr std::uint32_t kWaterRangeShift = 6, kWaterPowerShift = 11, kWaterDepthShift = 16;
	constexpr std::uint32_t kGlowPlaceShift = 16;
	constexpr std::uint32_t kInstanceSnowBits = 0xFFC0 | kInstanceSnow;  ///< All but the colour
	constexpr std::uint32_t kSnowSteepShift = 6, kSnowColorShift = 16;   ///< Emissive instances store their glow index in place of the snow colour

	struct Bounds
	{
		float3 min{ FLT_MAX, FLT_MAX, FLT_MAX };
		float3 max{ -FLT_MAX, -FLT_MAX, -FLT_MAX };

		void Add(const float3& a_point);
		void Add(const Bounds& a_other);
		bool Empty() const { return min.x > max.x; }
		float HalfArea() const;
	};

	/** @brief Builds a BVH over instance bounds with one instance per leaf. a_order receives the instance indices in leaf order. */
	std::vector<BvhNode> BuildInstanceBvh(std::span<const Bounds> a_bounds, std::vector<std::uint32_t>& a_order);

	/** @brief Builds a BVH over triangles of three corners each. a_order receives the triangle indices in leaf order. Spatial
	 *  splits can put a triangle into several leaves, so indices may repeat. */
	std::vector<BvhNode> BuildTriangleBvh(std::span<const float4> a_corners, std::vector<std::uint32_t>& a_order);

	/** @brief Offsets the indices in a BVH for a buffer in which the nodes after the root start at a_firstNode and the
	 *  primitives at a_firstLeaf. The root can be stored anywhere, as no other node of the BVH refers to it. */
	void MoveBvh(std::span<BvhNode> a_nodes, std::uint32_t a_firstNode, std::uint32_t a_firstLeaf);

	/** @brief A root for two BVHs whose own roots follow it in the buffer. */
	BvhNode JoinBvhs(const BvhNode& a_first, const BvhNode& a_second);

	/** @brief Builds a BVH of moderate quality very quickly, by sorting the instances along a Morton curve and grouping each
	 *  eight neighbours. a_order receives the instance indices in leaf order. */
	std::vector<BvhNode> BuildSortedBvh(std::span<const Bounds> a_bounds, std::vector<std::uint32_t>& a_order);

	/** @brief Rest pose bounds of the vertices that a bone influences. A posed vertex lies between its positions under each of
	 *  its bones, so the posed boxes of all bones together contain the posed mesh. */
	struct BoneBounds
	{
		std::uint32_t bone = 0;
		Bounds bounds;
	};

	/** @brief Bone weights and indices of a vertex, as the game stores them. */
	struct SkinVertex
	{
		std::uint16_t weights[4];  ///< Half floats
		std::uint8_t bones[4];
	};
	static_assert(sizeof(SkinVertex) == 12);

	/** @brief A mesh ready for upload. */
	struct MeshData
	{
		// Only for skinned meshes
		std::vector<BoneBounds> bones;
		std::vector<SkinVertex> skin;
		std::vector<std::uint32_t> levels;  ///< First node of each tree level, then the node count

		std::vector<BvhNode> nodes;
		std::vector<BvhTriangle> triangles;
		std::vector<BakeVertex> vertices;
		Bounds bounds;
		float uvDensity = 1.0f;  ///< Mean texture coordinate length across a triangle
	};

	/** @brief Vertices and indices of a mesh in CPU memory, in the game's formats. Input of BuildMesh. */
	struct MeshSource
	{
		const std::uint8_t* vertices = nullptr;
		const std::uint16_t* indices = nullptr;
		std::uint64_t descriptor = 0;
		std::uint32_t vertexCount = 0;
		std::uint32_t triangleCount = 0;
		const float4* positions = nullptr;  ///< Separate positions, as of morphed faces. Null if they are in vertices
		bool skinned = false;               ///< The mesh will be posed by its bones

		std::uint32_t Stride() const { return static_cast<std::uint32_t>(descriptor & 0xF) * 4; }
		std::uint64_t ContentHash() const;
	};

	/** @brief Decodes and simplifies a mesh and builds its BVH. Returns null if it has no usable triangle. */
	std::unique_ptr<MeshData> BuildMesh(const MeshSource& a_source);

	/** @brief Runs jobs on a few low priority threads. */
	class Workers
	{
	public:
		explicit Workers(std::uint32_t a_threads);
		~Workers();
		/** @brief Queues a job, ahead of all others if a_first. */
		void Push(std::function<void()> a_job, bool a_first = false);

	private:
		void Run(std::stop_token a_stop);

		std::mutex mutex;
		std::condition_variable_any wake;
		std::deque<std::function<void()>> jobs;
		std::vector<std::jthread> threads;
	};

	/** @brief Creates a structured buffer with views of all its elements: an SRV, and with a_unordered a UAV. The CPU can only
	 *  map it with a_dynamic, which excludes a_unordered. */
	std::unique_ptr<StructuredBuffer> MakeStructuredBuffer(std::uint32_t a_stride, std::uint32_t a_count, const char* a_name, bool a_unordered, bool a_dynamic);

	/** @brief Allocates ranges of elements in a GPU buffer, which is replaced by a larger copy when full. */
	class BufferPool
	{
	public:
		BufferPool(const char* a_name, std::uint32_t a_stride, std::uint32_t a_capacity, bool a_unordered);

		std::uint32_t Allocate(std::uint32_t a_count);
		/** @brief Whether Allocate can do without a larger buffer. */
		bool Fits(std::uint32_t a_count) const
		{
			return std::ranges::any_of(freeRanges, [&](const auto& a_range) { return a_range.second >= a_count; });
		}
		void Free(std::uint32_t a_first, std::uint32_t a_count);
		void Upload(std::uint32_t a_first, const void* a_data, std::uint32_t a_count);
		ID3D11ShaderResourceView* SRV() const { return buffer->SRV(); }
		ID3D11UnorderedAccessView* UAV() const { return buffer->UAV(); }
		std::uint32_t Used() const { return used; }
		std::uint64_t Bytes() const { return static_cast<std::uint64_t>(capacity) * stride; }

	private:
		void Grow(std::uint32_t a_needed);

		std::string name;
		std::uint32_t stride;
		std::uint32_t capacity;
		bool unordered;
		std::uint32_t used = 0;
		std::map<std::uint32_t, std::uint32_t> freeRanges;  ///< First element to count
		std::unique_ptr<StructuredBuffer> buffer;
	};
}
