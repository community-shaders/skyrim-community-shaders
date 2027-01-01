#include "Features/DrawcallLimitFix/Features/TreeWind/TreeList.h"

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeAnimation.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "Utils/VersionedRelocation.h"

namespace DCLF::Features::TreeWind::TreeList
{
	namespace
	{
		constexpr Engine::Offset kListLoop{ { 27094 }, { 26498 } };                  // (manager, process): the tree list's loop
		constexpr Engine::Offset kListLoopCall{ { 27093, 0xb1 }, { 26497, 0xb6 } };  // its call in the manager's update

		struct ListLoop
		{
			static void thunk(std::byte* a_manager, std::byte* a_process)
			{
				// The loop reads the process's camera untested, and there is none until the first main cull. AE tests it before the call, SE does not.
				if (!Engine::At<const void*>(a_process, 0x18))
					return;
				TreeAnimation::BeforeListLoop(a_manager);
				{
					// The loop stores each visited tree's LOD switch twice. The scene sees only the last.
					Extensions::SwitchEventHold hold;
					func(a_manager, a_process);
				}
				TreeAnimation::AfterListLoop();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		// Chained. Preflight required a CALL.
		const auto base = REL::Module::get().base();
		if (!Util::VersionedRelocation::IsCallTo(base + kListLoopCall, base + kListLoop))
			logger::info("[DCLF] tree manager: the list loop's call is hooked by {}; DCLF's thunk chains onto it", HookSites::BranchTargetModule(base + kListLoopCall));
		stl::write_thunk_call<ListLoop>(base + kListLoopCall);
		logger::info("[DCLF] tree manager: the list loop's call detoured (owned trees' multibound results from DCLF's verdicts)");
	}

	void Preflight() { HookSites::RequireCall("the tree manager's list loop call", REL::Module::get().base() + kListLoopCall); }
}
