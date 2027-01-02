#pragma once

// The capture's hooks push events from any thread, the render thread drains them, and the depth commit uploads what changed into the GPU
// tables (GrassTables.cpp). Shapes live in slots, their instances in ranges of one flat table.

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include <winrt/base.h>

#include "Features/DrawcallLimitFix/Features/Grass/GrassLayout.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/GrassOptimizations/GrassMeshLibrary.h"
#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/Gpu/LeasedMeshes.h"
#include "TruePBR.h"

struct ID3D11Buffer;

namespace DCLF::Features::Grass
{
	struct MeshSource
	{
		const void* key = nullptr;                               // the BSGraphics::TriShape, or the LOD mesh entry
		winrt::com_ptr<ID3D11Buffer> vertexBuffer, indexBuffer;  // held from the capture on, and leased again after a move
		std::uint64_t vertexDesc = 0;
		std::uint32_t indexCount = 0, vertexCount = 0;
		float canopyHeight = 1.0f;
		float occlusionRadius = 0.0f;
		bool pinBase = true;
	};

	/** @brief Chosen from a grass type's GRAS record when the engine loads it. */
	enum class GrassWindClass : std::uint32_t
	{
		kNormal = 0,      // Full grass wind.
		kStill = 1,       // Low ground cover its author froze with a near-zero wave period: no wind at all.
		kUnderwater = 2,  // Placed under water: the vanilla wave along the model's own axis, no air wind.
	};

	/** @brief Shapes with equal keys share a bucket. */
	struct BucketKey
	{
		const void* mesh = nullptr;
		const void* material = nullptr;
		const void* diffuse = nullptr;
		std::uint64_t vertexDesc = 0;
		std::uint32_t clampMode = 0;
		float alphaRef = 0.0f;
		std::array<float, 2> windDirection{ 0.0f, 1.0f };
		GrassWindClass windClass = GrassWindClass::kNormal;
		bool pbr = false, sphereNormal = false, uniformScale = false;
		bool pinBase = true;  // the full mesh's; a LOD mesh has its own (MeshSource)
		bool operator==(const BucketKey&) const = default;
	};

	struct BucketKeyHash
	{
		using is_avalanching = void;
		std::uint64_t operator()(const BucketKey& a_key) const noexcept;
	};

	/** @brief The textures stay referenced while the bucket lives. */
	struct BucketSource
	{
		RE::NiPointer<RE::NiSourceTexture> diffuse, normal, rmaos, features0, features1, emissive, displacement;
		float boundCenter[3]{};
		float modelRadius = 0.0f;
		float canopyHeight = 1.0f;  // GrassLighting::GetCanopyHeight
		float wavePeriod = 1.0f;
		std::uint32_t triangleCount = 0;
		::TruePBR::GrassPBRConstants pbr{ .params5 = { -1.0f } };  // zero but for the fuzz roughness when the key is not pbr
	};

	/** @brief Null for a missing map. The bucket's source or its LOD meshes (Bucket::lods) hold them. */
	struct TierTextures
	{
		const RE::NiSourceTexture *diffuse = nullptr, *normal = nullptr, *rmaos = nullptr, *features0 = nullptr, *features1 = nullptr, *emissive = nullptr,
								  *displacement = nullptr;
	};

	/** @brief Remove fires for every BSMultiStreamInstanceTriShape destroyed, grass or not. */
	struct Event
	{
		enum class Kind : std::uint8_t
		{
			Add,
			RemoveGroup,
			Remove
		};
		Kind kind = Kind::Add;
		const void* shape = nullptr;                            // a key only: the shape may be dead
		std::uint32_t group = 0;                                // unused by Remove
		::GrassMeshLibrary::RegisteredMesh* lodMesh = nullptr;  // null until LoadGrassType names it
		std::vector<GrassInstances::Instance> instances;
		std::array<float, 3> origin{};
		BucketKey key;
		BucketSource source;
		MeshSource mesh;
	};

	inline RenderGraph::Frame::EventQueue<Event> events;

	/** @brief One group of a shape. The engine adds and removes groups per cell. */
	struct Group
	{
		std::vector<GrassInstances::Instance> instances;
		std::uint32_t bucket = 0;
		std::uint32_t first = 0;  // in the instance table
		GrassInstances::ShapeRow row;
	};

	/** @brief The shape slot by the engine's group index. */
	using Shape = ankerl::unordered_dense::map<std::uint32_t, std::uint32_t>;

	struct Mesh : LeasedMesh<MeshSource, GrassInstances::MeshRow>
	{
		std::uint32_t arenaFirst = 0, arenaIndices = 0;  // its range of the index arena (MeshArenaIndices)
	};

	struct Bucket
	{
		BucketKey key;
		BucketSource source;
		std::uint32_t slot = 0;
		std::uint32_t shapes = 0;  // shape groups drawn in it
		std::uint32_t total = 0;
		std::array<const void*, GrassInstances::kTiers> meshes{};
		struct Tier
		{
			TierTextures textures;
			OwnedRow<GrassInstances::TextureRow> row;
			bool drawable = false;  // was bound once, so the row names textures it holds
			bool bound = false;     // the row names the textures' current windows
			bool reported = false;  // a texture it cannot have was reported
		};
		std::array<Tier, GrassInstances::kTiers> tiers;
		::GrassMeshLibrary::RegisteredMesh* lodMesh = nullptr;
		std::shared_ptr<const ::GrassMeshLibrary::Lods> lods;
		bool lodPending = false;        // the tiers don't have the LOD meshes yet
		GrassInstances::BucketRow row;  // without the samplers
		bool live = false;
	};

	struct Stats
	{
		std::uint64_t adds = 0, removes = 0, groupRemoves = 0;
	};

	/** @brief When any bucket's instance total or meshes change, every bucket's visible bases are laid out again and every bucket row is resent. */
	class Mirror
	{
	public:
		using Shapes = ankerl::unordered_dense::map<const void*, Shape>;
		using Buckets = std::vector<Bucket>;  // by slot

		/** @brief a_fadeClock is the frame's spawn fade clock (TakenFadeClock), which new spawns start at. */
		void Drain(float a_fadeClock);
		std::size_t Size() const { return shapes.size(); }
		std::uint64_t InstanceCount() const { return instanceCount; }
		std::size_t BucketCount() const { return bucketIndex.size(); }
		std::size_t MeshCount() const { return meshes.All().size(); }
		float FadeClock() const { return fadeClock; }
		Stats TakeStats() { return std::exchange(stats, {}); }
		struct Readiness
		{
			std::uint32_t meshesResolved = 0, meshesFailed = 0, meshesPending = 0, bucketsDrawable = 0;
		};
		Readiness ReadinessOf() const;

		/** @brief High-water marks. */
		std::uint32_t InstanceSlots() const { return instanceSlots; }
		std::uint32_t ShapeSlots() const { return shapeSlots.Size(); }
		std::uint32_t BucketSlots() const { return static_cast<std::uint32_t>(buckets.size()); }
		/** @brief Any thread. Whether the last drain left bucket slots. */
		bool HasBuckets() const { return hasBuckets.load(std::memory_order_acquire); }
		std::uint32_t MeshSlots() const { return meshes.Slots(); }
		std::uint32_t IndexArenaEnd() const { return indexEnd; }
		/** @brief For a new table backing. */
		void MarkAllChanged();

		struct Changes
		{
			std::vector<std::uint32_t> shapes, buckets, meshes;
		};
		/** @brief A mesh without a lease draws nothing, and its tier names kNoMesh. */
		void TakeChanges(Changes& a_changes);
		/** @brief A free slot has a count of 0 and no instances. */
		const GrassInstances::ShapeRow& SlotRow(std::uint32_t a_slot) const { return groups[a_slot].row; }
		const std::vector<GrassInstances::Instance>& SlotInstances(std::uint32_t a_slot) const { return groups[a_slot].instances; }
		const GrassInstances::MeshRow& MeshSlotRow(std::uint32_t a_slot) const;
		/** @brief Null when the slot is free. */
		const Mesh* MeshIn(std::uint32_t a_slot) const { return meshes.In(a_slot); }
		Bucket* SlotBucket(std::uint32_t a_slot);
		void MarkBucket(std::uint32_t a_slot) { bucketSlots.Mark(a_slot); }
		/** @brief Leases no table names any more. The next execution holds them until it retires. */
		std::vector<std::shared_ptr<const void>> TakeRetired() { return meshes.TakeRetired(); }
		std::size_t RetiredCount() const { return meshes.RetiredCount(); }
		/** @brief Marks the rows of meshes whose buffers moved. Before TakeRetired and TakeChanges at every commit: the log of moves does not wait. */
		void FollowMoves();

	private:
		void Apply(Event&& a_event);
		/** @brief Null when the mirror does not hold it. Good until the next add. */
		const Group* FindGroup(const void* a_shape, std::uint32_t a_group) const;
		void RemoveShape(const void* a_shape);
		void RemoveGroup(Shape& a_shape, std::uint32_t a_group);
		void ReleaseGroup(Group& a_group);
		std::uint32_t AllocateRange(std::uint32_t a_count);
		void FreeRange(std::uint32_t a_first, std::uint32_t a_count);
		Bucket& AddBucketUser(Event& a_event);
		void RemoveBucketUser(std::uint32_t a_slot, std::uint32_t a_instances);
		void ResolveLods();
		const void* AddMeshUser(MeshSource&& a_source);
		void RemoveMeshUser(const void* a_key);
		void LayOutVisible();
		/** @brief Fills a leased mesh's row. Returns why it cannot be drawn, or null. */
		static const char* FillMesh(Mesh& a_mesh);

		Shapes shapes;
		Buckets buckets;
		ankerl::unordered_dense::map<BucketKey, std::uint32_t, BucketKeyHash> bucketIndex;
		MarkedSlots shapeSlots, bucketSlots;
		std::vector<std::uint32_t> bucketGenerations;  // by slot: the buckets that left it, for TextureFeedback::TenancyOf
		std::vector<Group> groups;                     // by shape slot, empty when free
		bool layoutStale = false;
		LeasedMeshes<Mesh> meshes;
		// A mesh's range stays where it is while the mesh lives. GrassIndicesCS writes every range again each frame before the draws, so a range
		// can change owners between two commits.
		std::map<std::uint32_t, std::uint32_t> freeIndices;  // first to count, coalesced
		std::uint32_t indexEnd = 0;
		std::uint32_t instanceSlots = 0;
		std::uint64_t instanceCount = 0;
		std::map<std::uint32_t, std::uint32_t> freeRanges;  // first to count, coalesced
		std::uint32_t lodPending = 0;
		std::atomic<bool> hasBuckets = false;
		float fadeClock = 0.0f;
		Stats stats;
	};

	/** @brief Drained every frame, also while grass isn't drawn. */
	Mirror& RenderMirror();
}
