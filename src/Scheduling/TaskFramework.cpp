#include "Scheduling/TaskFramework.h"

#include "RenderGraph/Fatal.h"
#include "Scheduling/EngineJobs.h"
#include "Simulation/Step.h"
#include "Utils/Switches.h"

#include <tsf/tsf_embed.h>
#include <tsf/tsf_loader.h>

namespace Scheduling::TaskFramework
{
	namespace
	{
		void LogSink(std::int32_t a_level, const char* a_message)
		{
			switch (a_level) {
			case TSF_LOG_DEBUG:
				logger::debug("[TSF] {}", a_message);
				break;
			case TSF_LOG_WARN:
				logger::warn("[TSF] {}", a_message);
				break;
			case TSF_LOG_ERROR:
				logger::error("[TSF] {}", a_message);
				break;
			default:
				logger::info("[TSF] {}", a_message);
				break;
			}
		}

		[[noreturn]] void Fail(std::string_view a_why) { RenderGraph::Fatal("scheduler", a_why); }

		std::string NameOf(const TSF_CandidateInfo& a_provider)
		{
			char version[32];
			return fmt::format("{} {}", a_provider.hostName, TSF_FormatVersion(a_provider.implVersion, version, sizeof(version)));
		}

		void CheckEngineJobs(const TSF_EngineJobsApi* a_jobs, const TSF_CandidateInfo& a_provider)
		{
			TSF_EngineJobsState state{ .size = sizeof(TSF_EngineJobsState) };
			if (!a_jobs || a_jobs->GetState(&state) != TSF_OK)
				Fail(fmt::format("the shared task scheduler ({}) has no interface for Skyrim's job lists", NameOf(a_provider)));
			if (state.state == TSF_ENGINE_JOBS_INSTALLED)
				return;
			if (state.state == TSF_ENGINE_JOBS_DISABLED) {
				// The lane's hooks expect the lists on the host threads.
				if (Simulation::Running() == Simulation::Variant::Lane)
					Fail(fmt::format(
						"Skyrim's job lists do not run on the shared task scheduler: {}. CS needs them there. Remove the line \"Enable = 0\" under [EngineJobs] in "
						"Data/SKSE/Plugins/SSETaskSchedulingFramework.ini (or the switch CS_ENGINE_JOBS=0), or turn the simulation lane off as well: \"Mode\" of "
						"\"Simulation Lane\" set to \"Off\" under \"Advanced\" in Community Shaders' settings file",
						state.reason));
				logger::info("[EngineJobs] Skyrim's JobThreads run its job lists: {}", state.reason);
				return;
			}
			Fail(fmt::format("the shared task scheduler ({}) could not take over Skyrim's job lists: {}", NameOf(a_provider), state.reason));
		}

		Connection Make()
		{
			Connection made;
			made.api = TSF_Embed_OnPostLoad();
			const auto* provider = TSF_FindProvider();
			if (!provider)
				Fail("no copy of SSETaskSchedulingFramework could start; its lines above say why");
			// This copy is a candidate, so only a pin in SSETaskSchedulingFramework.ini makes an older one the provider. A newer one may have
			// dropped a pre-release ABI.
			if (!made.api && provider->abiOldestMajor > TSF_ABI_MAJOR)
				Fail(fmt::format("the shared task scheduler is {}, which no longer serves the version that CS was built for (ABI {}). Update CS", NameOf(*provider),
					TSF_ABI_MAJOR));
			if (!made.api)
				Fail(fmt::format(
					"the shared task scheduler is {}, which is older than CS needs (ABI {}.{}). Remove PinHost and PinVersion from [Election] in "
					"Data/SKSE/Plugins/SSETaskSchedulingFramework.ini",
					NameOf(*provider), TSF_ABI_MAJOR, TSF_ABI_MINOR));
			// The render thread.
			made.hotThreads = 1u;
			const TSF_ClientDesc desc{
				.size = sizeof(TSF_ClientDesc),
				.flags = TSF_CLIENT_RENDERER,
				.name = "CommunityShaders",
				.hotThreads = made.hotThreads,
				.onFatal = [](const char* a_what, void*) { RenderGraph::Fatal("engine jobs", a_what); },
			};
			if (const auto result = made.api->CreateClient(&desc, &made.client); result != TSF_OK)
				Fail(fmt::format("the shared task scheduler ({}) refused CS as its renderer ({}): {}", NameOf(*provider), result,
					result == TSF_E_UNSUPPORTED ? "another plugin is the renderer already" : "its lines above may say why"));
			// The startup compiles may take every worker. FrameDriver sets this from each render frame's snapshot later.
			made.api->SetBackgroundWide(made.client, 1);
			made.engineJobs = static_cast<const TSF_EngineJobsApi*>(made.api->GetInterface(TSF_INTERFACE_ENGINE_JOBS, TSF_ENGINE_JOBS_MINOR));
			CheckEngineJobs(made.engineJobs, *provider);
			EngineJobs::Attach(*made.engineJobs);
			logger::info("[Scheduler] SSETaskSchedulingFramework's provider is {}", NameOf(*provider));
			return made;
		}

		std::atomic<bool> g_postLoad{ false };
	}

	void Prepare()
	{
		TSF_Embed_SetLogSink(&LogSink);
		TSF_Embed_SetThreadPrefix("CS");
		// To tell a fault of the takeover from the engine's own.
		if (Switches::Off("CS_ENGINE_JOBS"))
			::SetEnvironmentVariableA("TSF_ENGINE_JOBS", "0");
	}

	void Connect()
	{
		g_postLoad.store(true);
		(void)Get();
	}

	void ElectOnly() { (void)TSF_Embed_OnPostLoad(); }

	const Connection& Get()
	{
		static const Connection connection = [] {
			if (!g_postLoad.load())
				logger::warn("[Scheduler] used before SKSE's kPostLoad (thread {}), so the provider is elected now, among the plugins loaded so far", ::GetCurrentThreadId());
			return Make();
		}();
		return connection;
	}
}
