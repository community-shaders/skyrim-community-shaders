// The actors' move writers fill reserved slots next to Core's own.

#include "Features/DrawcallLimitFix/Features/Actors/Actors.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Extensions/EngineEvents.h"

#include <cstddef>
#include <cstdint>

namespace DCLF::Features::Actors
{
	namespace
	{
		void OnActorMove(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			Extensions::PushReservedMove(SceneWriter::Arg<RE::Actor*>(a_event, 0), Api::MoveReach::WithPlacements);
		}

		// The ragdoll job's (AE 41373) list: the actors' handles at +0x30, their count at +0x40.
		void OnRagdollJob(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto* list = SceneWriter::Arg<const std::byte*>(a_event, 0);
			const auto* handles = *reinterpret_cast<const RE::RefHandle* const*>(list + 0x30);
			const auto count = *reinterpret_cast<const std::uint32_t*>(list + 0x40);
			for (std::uint32_t i = 0; handles && i < count; ++i) {
				RE::NiPointer<RE::TESObjectREFR> reference;
				if (RE::LookupReferenceByHandle(handles[i], reference))
					Extensions::PushReservedMove(reference.get(), Api::MoveReach::WithPlacements);
			}
		}
	}

	void InstallEngineEvents()
	{
		SceneWriter::FollowCall(SWF_HOOK_ACTOR_UPDATE_3D_POSITION, &OnActorMove, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_ACTOR_SKY_CELL_SKIN, &OnActorMove, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_ACTOR_RAGDOLL_JOB, &OnRagdollJob, SWF_PHASE_POST);
	}
}
