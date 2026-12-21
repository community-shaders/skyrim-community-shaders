#pragma once

#include "Layers.h"
#include <atomic>
#include <mutex>

namespace SkinPaint
{
	// The menu, SKSE callbacks and the game-thread collector share only the edit session.
	inline std::mutex guard;
	inline EditSession edit;
	inline std::atomic_bool dirty{};
	bool RegisterRecords();
	// Read only from a game-thread task.
	TintSlots ReadTintSlots();
	namespace Picker
	{
		bool Install();
		bool IsOpen();
		void NotifyTintChange();
		void Schedule(uint64_t now);
	}
}
