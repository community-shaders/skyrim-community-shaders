#pragma once

// CS's side of ORG's relocation, which gives a resource new memory and new bindless indices under the same identity. Code that caches
// an index, or hands out something only the old backing has, uses these helpers. Any thread, unless they say otherwise.

#include <rhi.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace org
{
	class GloballyIndexedResource;
	class Resource;
}

namespace RenderGraph::Relocation
{
	/**
	 * @brief The backing never moves from now on. For a resource whose address, view ref or raw handle was handed out. Skips one without a
	 * backing of its own (an import).
	 */
	void Pin(const org::Resource& a_resource);

	/**
	 * @brief Pins a_resource and returns its native resource. Take a handle, address or view for code outside the graph from this, since
	 * the backing could move between GetAPIResource and a later Pin.
	 */
	rhi::Resource PinnedResource(const org::Resource& a_resource);

	/**
	 * @brief Marks a_resource Written for good, so that ORG moves it only while the GPU is idle. For a buffer whose address or view ref went
	 * out; its holders read their addresses again in an AddBufferMovesListener. Leaves pinned resources alone, and those without a
	 * backing of their own.
	 */
	void FollowAtIdle(const org::Resource& a_resource);

	/**
	 * @brief Marks a_resource ReadOnly, so that ORG may move it at any time. Call it on the owner's thread once the last write was submitted.
	 * Leaves resources alone that are pinned, marked FollowAtIdle or without a backing of their own.
	 */
	void Seal(const std::shared_ptr<org::Resource>& a_resource);

	/** @brief Call before recording work that writes a sealed resource. Drops a move whose copy was already made. */
	void Unseal(org::Resource& a_resource);

	/** @brief Called after buffers with device addresses moved, or may have (lost journal entries). Runs in FollowBufferMoves; must not throw. */
	void AddBufferMovesListener(std::function<void()> a_listener);

	/**
	 * @brief Called after textures moved in place. a_complete is false when any may have moved (lost journal entries). For whoever keeps a
	 * view that ORG does not make again itself. Runs in FollowBufferMoves; must not throw.
	 */
	void AddTextureMovesListener(std::function<void(std::span<const std::uint64_t> a_resourceIDs, bool a_complete)> a_listener);

	/** @brief Tells the listeners what moved. Once a frame on the thread that seals it, after GraphHost::SealSubmitted. */
	void FollowBufferMoves();

	/** @brief The journal's sequence after the last move in place. Cached indices hold while it stands. */
	std::uint64_t InPlaceHead();
}
