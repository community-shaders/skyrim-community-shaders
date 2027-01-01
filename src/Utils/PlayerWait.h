#pragma once

#include <atomic>

namespace Util
{
	/** @brief Any thread: while one lives, the thread waits for the player in a dialog, and a missing Present or update is no hang. */
	class PlayerWaitScope
	{
	public:
		PlayerWaitScope() noexcept { live.fetch_add(1, std::memory_order_acq_rel); }
		~PlayerWaitScope() { live.fetch_sub(1, std::memory_order_acq_rel); }
		PlayerWaitScope(const PlayerWaitScope&) = delete;
		PlayerWaitScope& operator=(const PlayerWaitScope&) = delete;

		static bool Any() noexcept { return live.load(std::memory_order_acquire) > 0; }

	private:
		static inline std::atomic<int> live{ 0 };
	};
}
