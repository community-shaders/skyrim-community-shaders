#pragma once

#include <atomic>
#include <memory>

namespace Util
{
	/**
	 * @brief Whether a_pointer is the object's only owner, so the caller may write the object. No other thread may be able to copy
	 * a_pointer or make an owner from a weak_ptr.
	 */
	template <class T>
	[[nodiscard]] bool SoleOwner(const std::shared_ptr<T>& a_pointer)
	{
		if (a_pointer.use_count() != 1)
			return false;
		// use_count reads the count relaxed. The fence pairs with the last other owner's release, so what that owner read or wrote in
		// the object happened before what the caller writes.
		std::atomic_thread_fence(std::memory_order_acquire);
		return true;
	}
}
