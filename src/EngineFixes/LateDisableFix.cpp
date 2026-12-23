#include "LateDisableFix.h"

#include "EnginePorts/CodeCheck.h"
#include "Testing/Testing.h"

#include <atomic>

namespace
{
	std::atomic<std::uint64_t> g_dropped{ 0 };

	struct DisableTask
	{
		static void thunk(RE::Actor* a_actor)
		{
			// Without a process Disable makes no controller, and runs through.
			if (a_actor->GetFormID() == 0 && a_actor->GetActorRuntimeData().currentProcess) {
				g_dropped.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			func(a_actor);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void LateDisableFix::Install()
{
	if (REL::Module::IsVR()) {
		logger::info("[Engine Fixes] {} not applied: no verified VR addresses", GetName());
		return;
	}
	const auto site = REL::RelocationID(36016, 36991).address() + REL::Relocate(0xF81, 0x1128);
	RenderGraph::Engine::CodeCheck::RequireChainedCall("late disable fix", "the task queue's Disable", site, REL::RelocationID(36279, 37268).address());
	stl::write_thunk_call<DisableTask>(site);
	::Testing::RegisterExitReport([] { logger::info("[Engine Fixes] queued Disables dropped, their actor already collected: {}", g_dropped.load()); });
}
