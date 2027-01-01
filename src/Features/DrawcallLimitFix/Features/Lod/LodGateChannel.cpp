#include "Features/DrawcallLimitFix/Features/Lod/LodGateComponent.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodGates.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Lod::Gates
{
	namespace
	{
		// Game thread, in the game half. Told at the adoption and not by the scene lane, so the engine keeps the old blocks for as long
		// as a frame can still draw them.
		void Adopt(const Api::AdoptionContext& a_context)
		{
			for (const auto& delta : a_context.deltas)
				LodGates::Flip(static_cast<const GateFlip*>(delta.get())->token);
		}
	}

	void RegisterGates(Api::InstallContext& a_context)
	{
		LodGates::Install();
		// A stack channel keeps gate events in order with the incoming blocks' attaches.
		channel = a_context.RegisterEngineChannel({ .name = "LOD gates" });
		LodGates::NoteRegistered(channel);
		// No adoption guard is needed. A forced release reaches the scene as ordinary hidden and tracker events and wakes a pass.
		component = a_context.RegisterCoordinatorComponent({ .name = "LOD gates",
			.make = &MakeState,
			.retirement = { .forgot = &Forgot },
			.events = { .stacked = &ApplyGateEvent, .applied = &ApplyOutcomes, .detached = &RootDetached, .underMark = &UnderMark },
			.commit = { .settle = &Settle, .take = &Take },
			.adoption = { .adopt = &Adopt } });
		a_context.RegisterReportLines({ .name = "LOD gates",
			.point = Api::ReportPoint::Coordinator,
			.always = true,
			.component = component,
			.componentText = &GateLines });
	}
}
