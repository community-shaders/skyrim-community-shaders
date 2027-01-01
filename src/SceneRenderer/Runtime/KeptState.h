#pragma once

#include <ORGModuleServices/Async/KeptState.h>

// DCLF's persistent draw state is built from OMS's kept structures (org::async, KeptState.h).
// Storage reuse is org::async::keptStorageOptions.reuseStorage.
namespace SceneRenderer
{
	using org::async::ChangeJournal;
	using org::async::EventLog;
	using org::async::KeptArray;
	using org::async::KeptChunkStore;
	using org::async::KeptSharing;
	using org::async::KeptView;
	using org::async::KeptWholeArray;
	using org::async::LogCursor;
	using org::async::MarkedList;
	using org::async::SharedEventLog;

	/** @brief a_values' entry a_at, after growing the vector to hold it. New entries are a_new, or default ones. */
	template <class T, class... New>
	T& GrownTo(std::vector<T>& a_values, std::size_t a_at, const New&... a_new)
	{
		if (a_values.size() <= a_at)
			a_values.resize(a_at + 1, a_new...);
		return a_values[a_at];
	}
}
