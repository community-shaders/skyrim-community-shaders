#pragma once

#include <intrin.h>

namespace Snapshot
{
	/**
	* @brief Takes one off an interlocked reference count unless it is the last one. The test and the decrement are one exchange: whoever
	* else counts down at the same moment, this never takes the count to 0, and a false return leaves the caller's own reference counted.
	* After a true return the object may be freed at any time.
	*/
	inline bool DecrementUnlessLast(volatile long& a_count)
	{
		for (long seen = a_count; seen > 1;) {
			const long was = _InterlockedCompareExchange(&a_count, seen - 1, seen);
			if (was == seen)
				return true;
			seen = was;
		}
		return false;
	}
}
