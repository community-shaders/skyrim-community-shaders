#pragma once

// CS's side of ORG's resource relocation. A relocation keeps a resource's identity but gives its backing new memory, and
// in steady state new bindless indices. Code that caches an index, or hands out something only the old backing has, uses these helpers.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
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
	 * @brief Marks a_resource Written: ORG moves it only while the GPU is idle (a defragmentation at a loading screen), and CS
	 * follows the move through the relocation journal (FollowBufferMoves). For a buffer whose device address or buffer view ref
	 * went out to code that follows: a view ref keeps its slot through an idle move, and an address holder registers with
	 * AddBufferMovesListener. A pinned resource stays pinned, also when ORG pinned it by its memory (mapped or shared heaps).
	 * Skipped for a resource with no backing yet or none of its own. Seal leaves it Written. Any thread.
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
	 * @brief Adds a_listener, called by FollowBufferMoves after a commit that moved buffers with device addresses (or when
	 * journal entries were lost, so buffers may have moved). A listener refreshes the addresses it caches and keeps work made
	 * with the old ones from the GPU. It runs on FollowBufferMoves' thread and must not throw. Any thread.
	 */
	void AddBufferMovesListener(std::function<void()> a_listener);

	/**
	 * @brief Reads the relocation journal and tells the listeners when buffers moved. Call it once a frame on the thread that
	 * seals the frame, right after the host's relocation commit (GraphHost::SealSubmitted). Not for concurrent use.
	 */
	void FollowBufferMoves();

	/** @brief The journal's head: the sequence its next entry gets. Keep it beside a cached index to ask MovedSince later. Any thread. */
	std::uint64_t JournalHead();

	/**
	 * @brief Whether the journal moved a_resourceID at or after sequence a_from, or lost entries from there (then it may have).
	 * For a rare check, such as a mismatch already found: it copies the entries. Any thread.
	 */
	bool MovedSince(std::uint64_t a_from, std::uint64_t a_resourceID);
}
