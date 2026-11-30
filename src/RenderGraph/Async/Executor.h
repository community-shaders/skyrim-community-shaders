#pragma once

#include <ORGModuleServices/Async/TbbScheduler.h>

namespace RenderGraph::Frame
{
	// CS's executor is OMS's oneTBB scheduler: frame-critical jobs and the Coordinator and Scene strands at high priority,
	// Preparation at normal, Background at low, the blocking lane (Streaming), and the host threads that run Skyrim's job lists.
	// SharedExecutor (Lanes.h) makes CS's one instance.
	using Executor = org::async::TbbScheduler;
}
