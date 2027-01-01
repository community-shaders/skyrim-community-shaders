#pragma once

// Parentless nodes that a geometry draws, such as the node of a mesh particle system's meshes (Api::GeometryRootOf).
//
// No child edit names such a node: its geometry's subtree joins and leaves the world, and the node with it. So the tracker's hooks ask
// here at those edits, and the node joins and leaves as an attached parentless root. It counts as hidden while its geometry is, or anything
// above the geometry. With none in the world, an edit costs one atomic load.

#include <atomic>
#include <cstdint>
#include <vector>

namespace SceneRenderer
{
	namespace SceneCapture
	{
		struct Records;
	}

	namespace GeometryRoots
	{
		inline std::atomic<std::uint32_t> inWorld{ 0 };
		/** @brief Any thread. Whether any such node is in the world. */
		inline bool Any() { return inWorld.load(std::memory_order_acquire) != 0; }

		/** @brief Any thread. Whether a_object is such a node in the world. A key, never read. */
		bool Listed(const void* a_object);
		/** @brief Any thread that may read a_object: whether it is such a node and its geometry is hidden, or anything above that. */
		bool Hidden(const RE::NiAVObject& a_object);

		/** @brief The geometries of an attach's capture that draw such a node. In the attach's hook, where the keys are alive. */
		std::vector<const RE::BSGeometry*> OwnersIn(const SceneCapture::Records& a_captured);
		/** @brief In the hook of an attach into the world, after its event is pushed: the nodes a_owners draw join the world. */
		void Joined(const std::vector<const RE::BSGeometry*>& a_owners);
		/** @brief The same for every geometry under a_root, alive in the caller's hook. */
		void JoinedUnder(const RE::NiAVObject& a_root);
		/** @brief In the hook of a detach out of the world, before the engine's: the nodes drawn by geometries under a_root leave it. */
		void Leaving(const RE::NiAVObject& a_root);
		/** @brief In the hook of a hidden bit's write on a_object, after it. */
		void NoteHidden(const RE::NiAVObject& a_object);
		/** @brief Main thread, for the hidden sweep: a_geometry's node follows the hidden bits above it as they are now, whoever wrote them. */
		void Recheck(const RE::BSGeometry& a_geometry);

		/** @brief Main thread, in a category capture. The nodes in the world now. Each is held until it has left. */
		const std::vector<RE::NiPointer<RE::NiNode>>& Take();
	}
}
