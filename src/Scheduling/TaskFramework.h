#pragma once

#include <tsf/tsf.h>
#include <tsf/tsf_engine.h>

// SSETaskSchedulingFramework (extern/SSETaskSchedulingFramework): the CPU scheduler that CS shares with other plugins and with Skyrim's job
// lists. CS embeds a copy, which is one candidate in the election of the process's provider; a newer copy, standalone or in another
// plugin, wins it. RenderGraph::Frame::SharedExecutor is CS's scheduler on top.
namespace Scheduling::TaskFramework
{
	/** @brief Main thread, at plugin load: another plugin's election may activate the embedded copy before CS hears of kPostLoad. */
	void Prepare();

	/**
	 * @brief Runs the election and connects CS as the renderer. Main thread, at kPostLoad, before Main's init makes the JobThreads. Fatal when the provider
	 * is too old, another plugin is the renderer, or Skyrim's job lists could not be taken over.
	 */
	void Connect();

	/** @brief For the other plugins' elections, which still count on this copy when CS itself does not start. Main thread, at kPostLoad. */
	void ElectOnly();

	struct Connection
	{
		const TSF_Api* api = nullptr;
		TSF_Client client = nullptr;
		const TSF_EngineJobsApi* engineJobs = nullptr;
		unsigned hotThreads = 0;  // CS's own, without the main thread
	};
	/** @brief A use before kPostLoad connects then, among the copies loaded so far, and logs it. Any thread. */
	const Connection& Get();
}
