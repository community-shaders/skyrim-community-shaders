// The first-person view's points, which the frame driver calls: the culled bits, the depth range and the colour epoch. And the hook on
// Main::RenderPlayerView's call of Main::ClearMasks, which the driver makes as well.

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPersonView.h"
#include "Snapshot/EngineReads.h"

#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/EngineAccess/RenderThreadBudget.h"
#include "SceneRenderer/Extensions/Triggers.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Utils/NativeHooks.h"
#include "Utils/VersionedRelocation.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::FirstPerson
{
	namespace
	{
		Api::TriggerId colourRender;

		/** @brief Main::RenderPlayerView's call of Main::ClearMasks (SE 100410, AE 107128), in first person only. */
		std::uintptr_t ClearMasksSite() { return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x8BE, 0x8CE, 0x8EB); }

		/**
		* @brief Main::ClearMasks registers the first-person list culling process's entries into the first-person accumulator, unhides
		* the first-person root and sets the accumulator's +0x160. Nothing of it is needed: the list cull does not run (so the
		* list is empty), nothing draws from the accumulator, and the driver unhides the root just before.
		*/
		struct ClearMasks
		{
			static void thunk() { NativeHooks::Fired<ClearMasks>(); }
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void ColourDrawPoint()
	{
		RenderThreadBudget::Hook budget(RenderThreadBudget::Site::AfterOpaque);
		Extensions::TriggerScope trigger(colourRender);
		ExecuteColour();
	}

	void CullPoint()
	{
		// The hidden bits as the first-person cull saw them. Next frame's member chains read these.
		if (Extensions::ViewRegistered(gView))
			if (auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))
				FrameGlobals::NoteFirstPersonCulled(player->Get3D(true));
	}

	void DepthDrawPoint(bool a_controlDriven)
	{
		RenderThreadBudget::Hook budget(RenderThreadBudget::Site::ZPrepass);
		TakeDepthRange(a_controlDriven);
	}

	void PreflightHooks()
	{
		HookSites::RequireSkippingCall("Main::RenderPlayerView's call of Main::ClearMasks", ClearMasksSite(), "in graph mode");
	}

	void InstallHooks(Api::InstallContext& a_context)
	{
		colourRender = a_context.FindTrigger("fp.colour-render");
		stl::write_thunk_call<ClearMasks>(ClearMasksSite());
		NativeHooks::Reached<ClearMasks>("first person");
	}
}
