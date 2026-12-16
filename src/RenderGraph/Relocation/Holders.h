#pragma once

// CS's side of ORG's resource relocation. A relocation keeps a resource's identity but gives its backing new memory, and
// in steady state new bindless indices. Code that caches an index, or hands out something only the old backing has, uses these helpers.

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
	 * @brief Marks a_resource Pinned: its backing never moves. For a resource whose device address, buffer view ref or raw
	 * handle was handed out, or that CS made raw views of. Pinned stays: Seal leaves a pinned resource alone. A resource with
	 * no backing of its own (an import) is skipped. Any thread.
	 */
	void Pin(const org::Resource& a_resource);

	/**
	 * @brief Pins a_resource and returns the native resource it keeps from then on. Take a handle, an address or a view that goes to
	 * code outside the graph from this: a commit could switch the backing between a read of GetAPIResource and a later Pin. Any thread.
	 */
	rhi::Resource PinnedResource(const org::Resource& a_resource);

	/**
	 * @brief Marks a_resource Written, so ORG's mover leaves it where it is. For a buffer whose device address or buffer view ref
	 * went out: its holders could follow a move only while the GPU is idle, and the mover works while it runs. An address holder
	 * registers with AddBufferMovesListener, which tells it to read its addresses again. A pinned resource stays pinned, also when
	 * ORG pinned it by its memory (mapped or shared heaps). Skipped for a resource with no backing yet or none of its own. Seal
	 * leaves it Written. Any thread.
	 */
	void FollowAtIdle(const org::Resource& a_resource);

	/**
	 * @brief Marks a_resource ReadOnly: nothing writes it any more, so ORG may move it at any time (and the
	 * ORG_RELOCATION_STRESS switch picks it). Call it once the last write was submitted, from the thread that owns the
	 * resource. Skipped for a pinned resource, for one marked FollowAtIdle (a move while the GPU runs would leave its
	 * followers behind) and for one with no backing of its own (imports, exports).
	 */
	void Seal(const std::shared_ptr<org::Resource>& a_resource);

	/**
	 * @brief Marks a sealed resource Written again, before work that writes it is recorded: ORG leaves it where it is from then on, and
	 * drops a move whose copy was already made. Nothing changes for a resource that is not sealed. Any thread.
	 */
	void Unseal(org::Resource& a_resource);

	/**
	 * @brief Adds a_listener, called by FollowBufferMoves after a commit that moved buffers with device addresses (or when
	 * journal entries were lost, so buffers may have moved). A listener refreshes the addresses it caches and keeps work made
	 * with the old ones from the GPU. It runs on FollowBufferMoves' thread and must not throw. Any thread.
	 */
	void AddBufferMovesListener(std::function<void()> a_listener);

	/**
	 * @brief Adds a_listener, called by FollowBufferMoves after a commit that moved textures in place, with their resource IDs. a_complete
	 * is false when journal entries were lost, so any texture may have moved. For whoever keeps a view of a texture's image that ORG
	 * does not make again itself. It runs on FollowBufferMoves' thread and must not throw. Any thread.
	 */
	void AddTextureMovesListener(std::function<void(std::span<const std::uint64_t> a_resourceIDs, bool a_complete)> a_listener);

	/**
	 * @brief Reads the relocation journal and tells the listeners when buffers or textures moved. Call it once a frame on the thread that
	 * seals the frame, right after the host's relocation commit (GraphHost::SealSubmitted). Not for concurrent use.
	 */
	void FollowBufferMoves();

	/**
	 * @brief The journal's sequence after the last move in place, the only kind that gives a resource other indices. Cached indices
	 * hold while it stands, and MovedSince takes it. A resource replaced by a new one (a streaming window) leaves it alone. Any thread.
	 */
	std::uint64_t InPlaceHead();

	/**
	 * @brief Whether a_resourceID moved in place at or after sequence a_from, or the journal lost entries from there (then it may have).
	 * For a rare check, such as a mismatch already found: it copies the entries. Any thread.
	 */
	bool MovedSince(std::uint64_t a_from, std::uint64_t a_resourceID);
}
