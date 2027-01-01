#include "Scheduling/EngineJobs.h"

#include "RenderGraph/Fatal.h"

namespace Scheduling::EngineJobs
{
	namespace
	{
		// Set before the first list begins, when its provider runs the job lists.
		const TSF_EngineJobsApi* g_api = nullptr;

		thread_local std::uint32_t t_depth = 0;

		[[noreturn]] void Fail(std::string_view a_why) { RenderGraph::Fatal("engine jobs", a_why); }

		void OnRunBegins(std::uintptr_t*, void*) { ++t_depth; }
		void OnRunEnds(std::uintptr_t*, void*) { --t_depth; }
	}

	void Attach(const TSF_EngineJobsApi& a_api)
	{
		TSF_EngineJobsState state{ .size = sizeof(TSF_EngineJobsState) };
		if (a_api.GetState(&state) != TSF_OK || state.state != TSF_ENGINE_JOBS_INSTALLED)
			return;
		const TSF_EngineObserver observer{
			.size = sizeof(TSF_EngineObserver),
			.runBegins = &OnRunBegins,
			.runEnds = &OnRunEnds,
		};
		g_api = &a_api;
		if (a_api.AddObserver(&observer, nullptr) != TSF_OK)
			Fail("the shared task scheduler has no room for CS's observer of the job lists");
	}

	bool InJob() noexcept { return t_depth != 0; }

	bool Installed() noexcept { return g_api != nullptr; }

	const char* ListName(std::uint32_t a_list) noexcept { return g_api ? g_api->ListName(a_list) : ""; }
}
