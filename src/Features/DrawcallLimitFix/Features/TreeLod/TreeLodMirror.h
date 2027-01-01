#pragma once

// Tree LOD's event channel and the render thread's mirror of the engine's tree LOD groups, in slots for the TreeInstances tables.

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <winrt/base.h>

#include "Features/DrawcallLimitFix/Features/TreeLod/TreeInstancesLayout.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/Gpu/LeasedMeshes.h"

struct ID3D11Buffer;

namespace DCLF::Features::TreeLod
{
	/*
	 * Tree LOD (AE 1.6.1170).
	 * Each distant tree group is one BSMultiStreamInstanceTriShape under the LOD trees root (AE 402321). The refill
	 * (AE 31665) packs a group's records for AddGroup (vfunc 0x1E0), and the refill's callers and the detach (AE 31651) take them away with
	 * RemoveGroup (vfunc 0x1E8). So the mirror takes them there as events and never reads the blocks per frame.
	 */

	/** @brief A shape's mesh, as the shape holds it. */
	struct MeshSource
	{
		const void* key = nullptr;                               // the BSGraphics::TriShape
		winrt::com_ptr<ID3D11Buffer> vertexBuffer, indexBuffer;  // held from the hook on, and leased again after a move
		std::uint64_t vertexDesc = 0;
		std::uint32_t indexCount = 0;
	};

	/** @brief A group's records as the refill's rule packs them (PackGroup), or a removal. */
	struct Event
	{
		enum class Kind : std::uint8_t
		{
			Add,
			Remove
		};
		const void* shape = nullptr;  // a key: never dereferenced by the drain
		std::vector<TreeInstances::Instance> instances;
		Kind kind = Kind::Add;
		std::array<float, 3> translate{};
		float extent = 0.0f;
		MeshSource mesh;
	};

	/** @brief Pushed by the hooks on any thread and drained by the render thread. */
	inline RenderGraph::Frame::EventQueue<Event> events;

	/** @brief Packs a group's records by the refill's rule (AE 31665), with the engine's own conversions. */
	void PackGroup(bool a_allVisible, const RE::BGSDistantTreeBlock::TreeGroup& a_group, std::vector<TreeInstances::Instance>& a_out);

	/**
	 * @brief A mirrored group. After a block update its records can differ from the engine's, which keeps hidden records that the
	 * rule shows (BlockUpdate).
	 */
	struct Group
	{
		std::vector<TreeInstances::Instance> instances;
		std::uint32_t slot = 0;
		const void* mesh = nullptr;
		TreeInstances::ShapeRow row;
	};

	using Mesh = LeasedMesh<MeshSource, TreeInstances::MeshRow>;

	struct Stats
	{
		std::uint64_t adds = 0, changes = 0, removes = 0;
	};

	/**
	 * @brief Every tree LOD shape the engine has, with the records it draws, in slots for the GPU's tables. Render thread.
	 * Changed slots and new meshes wait for the depth commit (TakeChanges).
	 */
	class Mirror
	{
	public:
		using Groups = ankerl::unordered_dense::map<const void*, Group>;

		void Drain();
		std::size_t Size() const { return groups.size(); }
		/** @brief Any thread. Whether the last drain left groups. */
		bool HasGroups() const { return hasGroups.load(std::memory_order_acquire); }
		std::size_t InstanceCount() const;
		Stats TakeStats() { return std::exchange(stats, {}); }

		/** @brief The slot high-water marks, which the GPU's tables must hold. */
		std::uint32_t ShapeSlots() const { return slots.Size(); }
		std::uint32_t MeshSlots() const { return meshes.Slots(); }
		/** @brief Marks every slot and mesh changed, for a new table backing. */
		void MarkAllChanged();
		/**
		 * @brief The changed shape and mesh slots since the last call, each once.
		 * A new mesh that cannot be leased draws nothing, and its shapes' rows name a mesh slot with no indices.
		 */
		void TakeChanges(std::vector<std::uint32_t>& a_slots, std::vector<std::uint32_t>& a_meshes);
		/** @brief The slot's group, or null when it is free. */
		const Group* GroupIn(std::uint32_t a_slot) const;
		/** @brief The slot's mesh, or null when it is free. */
		const Mesh* MeshIn(std::uint32_t a_slot) const { return meshes.In(a_slot); }
		/** @brief The largest index count of the meshes, the draw's vertices per instance. */
		std::uint32_t MaxIndices() const { return maxIndices; }
		/** @brief Leases of meshes no shape draws any more. The next execution holds them until it retires. */
		std::vector<std::shared_ptr<const void>> TakeRetired() { return meshes.TakeRetired(); }
		/** @brief The leases waiting for TakeRetired, for the holder table. */
		std::size_t RetiredCount() const { return meshes.RetiredCount(); }
		/**
		 * @brief Leases meshes whose buffers moved again and marks their rows changed. Once per commit, before TakeRetired and
		 * TakeChanges, also when the tables do not fit, since the registry's log of moves does not wait.
		 */
		void FollowMoves();

	private:
		void RemoveMeshUser(const void* a_key);

		Groups groups;
		MarkedSlots slots;
		std::vector<const void*> slotGroups;  // each slot's key in groups (null when free)
		LeasedMeshes<Mesh> meshes;
		std::uint32_t maxIndices = 0;
		std::atomic<bool> hasGroups = false;
		Stats stats;
	};

	/** @brief The render thread's mirror. Drained at the frame requests even when not running, and uploaded by the depth commit. */
	Mirror& RenderMirror();
}
