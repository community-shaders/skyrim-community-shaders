#include "Compat/Precision.h"

#include "Compat/Compat.h"
#include "EnginePorts/CodeCheck.h"
#include "SceneRenderer/Api/MaterialWrites.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/Physics.h"
#include "Utils/VersionedRelocation.h"

namespace Compat::Precision
{
	namespace
	{
		/** @brief Precision's main update. */
		struct MainUpdateCall
		{
			static void thunk()
			{
				const Simulation::Physics::WorldHold world;
				// A weapon trail fades by its material's alpha, stored here on each run of the fade.
				SceneRenderer::Api::BeginRepeatedWriter();
				func();
				SceneRenderer::Api::EndRepeatedWriter();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The Ragdoll post physics job's hit jobs, then Precision's world work. */
		struct HitJobsCall
		{
			static void Run(void* a_jobs) { func(a_jobs); }

			static void thunk(void* a_jobs)
			{
				// In an overlapped step this job runs beside the main thread's player phase: the work waits for the join.
				if (!Simulation::Lane::DeferAfterRagdolls(&Run, a_jobs))
					func(a_jobs);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool IsPluginCall(std::uintptr_t a_site)
		{
			namespace CodeCheck = RenderGraph::Engine::CodeCheck;
			return CodeCheck::BranchProblem(a_site, 0xE8).empty() && !CodeCheck::InGameCode(CodeCheck::BranchTarget(a_site));
		}
	}

	bool Install()
	{
		if (!Compat::IsLoaded(Mod::Precision))
			return true;
		const auto update = REL::RelocationID(35565, 36564).address() + Util::VersionedRelocation::Select(0x748, 0xC26, 0xC38);
		const auto hitJobs = REL::RelocationID(38112, 39068).address() + REL::Relocate(0x104, 0xFC);
		if (!IsPluginCall(update) || !IsPluginCall(hitJobs)) {
			logger::warn("[Compat] Precision: its calls in Main::Update and the Ragdoll post physics job are not where 2.0.6 puts them");
			return false;
		}
		stl::write_thunk_call<MainUpdateCall>(update);
		stl::write_thunk_call<HitJobsCall>(hitJobs);
		logger::info("[Compat] Precision: its main update holds the tail's Havok step off, and its hit-job work runs at the join");
		return true;
	}
}
