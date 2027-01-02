// The unheld-roots contribution over the particle manager's children, and the removal hook.

#include "Features/DrawcallLimitFix/Features/Particles/MasterParticles.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "Utils/VersionedRelocation.h"

#include <mutex>
#include <shared_mutex>
#include <vector>

namespace DCLF::Features::Particles::MasterParticles
{
	namespace
	{
		// Its lock is a BSReadWriteLock at the global + 8. The manager's update (AE 76601) clears an idle master's slot with SetAt when it has fewer
		// than 3 references and no live particles.
		constexpr Engine::Offset kManager{ { 411270 }, { 524630 } };
		constexpr Engine::Offset kRemovalCall{ { 76601, 0x69 }, { 74853, 0x69 } };
		constexpr Engine::Offset kArraySetAt{ { 70322 }, { 68970 } };

		constexpr std::size_t kChildrenArray = 0x110;  // NiNode::children (the NiTObjectArray SetAt is called on)

		RE::NiNode* Manager() { return Engine::Global<RE::NiNode*>(kManager); }

		RE::BSReadWriteLock& ManagerLock()
		{
			return *reinterpret_cast<RE::BSReadWriteLock*>(REL::Module::get().base() + kManager.Get() + sizeof(void*));
		}

		// Shared by the game thread's category capture, exclusive for the removal hook, so no removal lands between a master's listing and its
		// capture's pushes. Taken before the manager's lock. The removal hook runs on a job thread holding no lock (AE 19206).
		std::shared_mutex gate;
		bool installed = false;

		void Gather(Api::UnheldRootSink& a_sink)
		{
			auto* manager = Manager();
			if (!manager)
				return;
			static std::vector<RE::NiNode*> masters;
			masters.clear();
			// AttachChild grows the array under this lock. The removal hook waits for the gate, so no slot read here is cleared before its master is pinned.
			auto& lock = ManagerLock();
			lock.LockForRead();
			for (const auto& child : Engine::Children(*manager)) {
				auto* master = child ? child->AsNode() : nullptr;
				if (master && !master->parent)
					masters.push_back(master);
			}
			lock.UnlockForRead();
			for (auto* master : masters)
				a_sink.Add(master);
		}

		/** @brief Its detach is pushed first, as a child edit's would be. */
		struct RemovalHook
		{
			static void thunk(void* a_array, std::uint32_t a_index, void* a_value)
			{
				auto* manager = reinterpret_cast<RE::NiNode*>(static_cast<std::byte*>(a_array) - kChildrenArray);
				std::unique_lock lock(gate);
				const auto& children = manager->GetChildren();
				if (RE::NiAVObject* master = a_index < children.free_idx() ? children[static_cast<std::remove_cvref_t<decltype(children)>::size_type>(a_index)].get() : nullptr)
					SceneTracker::Get().PushDetached(master, manager);
				func(a_array, a_index, a_value);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool SitesKnown() { return kManager.Known() && kRemovalCall.Known() && kArraySetAt.Known(); }
	}

	void Preflight()
	{
		HookSites::RequireKnown("the particle manager's master removal", SitesKnown());
		if (SitesKnown())
			HookSites::RequireCall("the particle manager's master removal (AE 76601, SetAt of an idle master's slot)", REL::Offset(kRemovalCall).address());
	}

	void Install(Api::InstallContext& a_context)
	{
		if (installed)
			return;
		// A call to any other game function means the code moved. Nothing else draws the masters, so that is fatal (HookSites::Conflicts).
		const auto removal = REL::Offset(kRemovalCall).address();
		const auto setAt = REL::Offset(kArraySetAt).address();
		if (!Util::VersionedRelocation::IsCallTo(removal, setAt)) {
			const auto module = HookSites::BranchTargetModule(removal);
			if (module == HookSites::ModuleOf(setAt)) {
				HookSites::NoteFailed("the particle manager's master removal (AE 76601)", "its call does not reach SetAt");
				return;
			}
			logger::info("[DCLF] master particles: the master removal at {:#x} is hooked by {}; DCLF's thunk chains onto it", removal, module);
		}
		stl::write_thunk_call<RemovalHook>(removal);
		a_context.RegisterUnheldRoots({ .owner = &Manager, .enter = [] { gate.lock_shared(); }, .leave = [] { gate.unlock_shared(); }, .gather = &Gather });
		installed = true;
		logger::info("[DCLF] master particles: on: the particle manager's masters are unheld category roots; removal hooked at {:#x}", removal);
	}
}
