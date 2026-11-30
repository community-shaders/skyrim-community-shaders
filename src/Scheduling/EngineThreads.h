#pragma once

// Priorities CS sets on Skyrim's own threads (docs/development/plans/cpu-scheduling.md, phase 1).
//
// JobListManager's serving thread runs the frame's job lists in order each update. Every BSThread starts below normal; the
// serving thread is raised to above normal so the lists it orders do not wait behind CS's workers. The main thread is raised
// by Scheduling::EngineJobs::Install, whose wait blocks instead of spinning.

namespace Scheduling::EngineThreads
{
	/**
	* @brief Raises the serving thread to above normal. Main thread, once the data has loaded (the thread exists from Main's
	* init). Logs what it did. Does nothing in VR.
	*/
	void RaiseServingThread();
}
