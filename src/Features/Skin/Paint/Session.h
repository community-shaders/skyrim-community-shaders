#pragma once

#include "Layers.h"
#include <atomic>
#include <mutex>
#include <thread>

namespace SkinPaint
{
	// The menu, SKSE callbacks and the game-thread collector share only the edit session.
	inline std::mutex guard;
	inline EditSession edit;
	inline std::thread::id collectorThread;  // Protected by guard, like edit.
	inline std::atomic_bool dirty{};
	bool RegisterRecords();
	// Read only on the game thread.
	TintSlots ReadTintSlots();
	namespace Picker
	{
		bool Install();
		bool IsOpen();
		void NotifyTintChange();
		void Schedule(uint64_t now);
	}

	/// Accept only against the live mapping on the thread that collected it.
	/// The queued task and SKSE's save message can arrive in either order.
	inline void ConfirmTint()
	{
		std::unique_lock lock(guard);
		if (!edit.awaitingTint() || collectorThread != std::this_thread::get_id())
			return;
		const bool applied = edit.confirmTint(ReadTintSlots());
		dirty = true;
		lock.unlock();
		if (!applied)
			Picker::NotifyTintChange();
	}
}
