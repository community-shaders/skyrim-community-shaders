#include "LateDisableFix.h"

#include "EnginePorts/CodeCheck.h"
#include "Utils/VersionedRelocation.h"

#include <atomic>

namespace
{
	std::atomic<bool> g_droppedLogged{ false };

	struct DisableTask
	{
		static void thunk(RE::Actor* a_actor)
		{
			// Without a process Disable makes no controller.
			if (a_actor->GetFormID() == 0 && a_actor->GetActorRuntimeData().currentProcess) {
				if (!g_droppedLogged.exchange(true, std::memory_order_relaxed))
					logger::info("[Engine Fixes] Late Disable: dropped a queued Disable of an actor that was already collected");
				return;
			}
			func(a_actor);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

EngineFix::Result LateDisableFix::Install()
{
	const auto site = REL::RelocationID(36016, 36991).address() + REL::Relocate(0xF81, 0x1128);
	const auto target = Util::VersionedRelocation::GetCallTarget(site);
	if (target != REL::RelocationID(36279, 37268).address() && !(target && RenderGraph::Engine::CodeCheck::IsHook(target)))
		return Refuse("unexpected code at the task queue's Disable; another mod changed it");
	stl::write_thunk_call<DisableTask>(site);
	return Result::Applied;
}
