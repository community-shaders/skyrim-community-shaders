#pragma once

// FrameValues' own move events. The same hooks that feed the scene pass push into these queues too.
// FrameValues' producer is their one consumer. Neither side drains the other's queues.

#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "PoseWatch.h"
#include "RenderGraph/Async/EventQueue.h"

#include <atomic>

namespace DCLF::FrameValueMoves
{
	/** @brief Keys of what an update pass moved. Never dereferenced. */
	// Per frame there are thousands, so no wake. The next producer drains them.
	inline RenderGraph::Frame::EventQueue<const void*> keys;
	/** @brief Nodes pushed (PushNode) since the producer's last count. */
	inline std::atomic<std::uint64_t> nodePushes{ 0 };

	/** @brief Any thread. */
	inline void PushKey(const void* a_key)
	{
		if (a_key) {
			PoseWatch::OnMoveKey(a_key, PoseWatch::KeyStep::Pushed);
			keys.Push(a_key);
		}
	}

	/**
	 * @brief A node Havok wrote from its rigid body (FUN_140ea55a0), that gained a controller or that a plugin moved: the node and the
	 * nearest reference above it go out as keys. Call in the write hook, on the writer's thread, where the chain is the engine's to read.
	 */
	inline void PushNode(const RE::NiAVObject* a_node)
	{
		if (!a_node)
			return;
		nodePushes.fetch_add(1, std::memory_order_relaxed);
		PushKey(a_node);
		for (const RE::NiAVObject* at = a_node; at; at = at->parent)
			if (const auto* owner = Engine::Lifetime::ReferenceAtHook(*at)) {
				PushKey(owner);
				break;
			}
	}
}
