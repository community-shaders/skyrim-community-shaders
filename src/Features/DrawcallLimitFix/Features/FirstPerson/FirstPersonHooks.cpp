// The first-person view's engine hooks. Two are on calls to the accumulator render (FUN_1414a90f0): RenderDepth's first-person draw
// takes the culled bits and depth range, Main::RenderFirstPersonView's runs the colour epoch. The third is Main::RenderPlayerView's
// call of Main::ClearMasks, which native does not make.

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPersonView.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Core/Engine/RenderThreadBudget.h"
#include "Features/DrawcallLimitFix/Core/Engine/ShellState.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Views.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Triggers.h"
#include "Features/DrawcallLimitFix/Core/Settings/Toggles.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Utils/VersionedRelocation.h"

namespace DCLF::Features::FirstPerson
{
	namespace
	{
		// SE calls StartAccumulating instead of inlining it, but both sites are plain CALLs (E8) on both runtimes.
		namespace Address
		{
			inline constexpr Engine::Offset kDepthFirstPersonDraw{ { 107139, 0x94e }, { 100421, 0x427 } };
			inline constexpr Engine::Offset kFirstPersonViewDraw{ { 107129, 0x101 }, { 100411, 0x103 } };
			inline constexpr Engine::Offset kAccumulatorRender{ { 106436 }, { 99789 } };  // FUN_1414a90f0
		}

		Api::TriggerId colourRender;

		// AE 0x1414cd47e, after the root's first-person cull and before kPOST_ZPREPASS_COPY. DCLF's depth epoch already drew
		// into the same depth, and no world depth draws in between.
		struct RenderDepth_FirstPersonDraw
		{
			static void thunk(void* a_camera, void* a_accumulator, std::uint32_t a_flags)
			{
				CullPoint();
				DepthDrawPoint(ShellState::Passes().depthControlDriven);
				func(a_camera, a_accumulator, a_flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// AE 0x1414cb7d1. DCLF's colour epoch draws first, then the engine draws whatever it still holds.
		struct RenderFirstPersonView_Draw
		{
			static void thunk(void* a_camera, void* a_accumulator, std::uint32_t a_flags)
			{
				ColourDrawPoint();
				// The epoch changed the context's targets: the engine's draw that follows binds its own again.
				CS_ENGINE_READ(Shaders, CapturePoint, globals::game::stateUpdateFlags)->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
				func(a_camera, a_accumulator, a_flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	namespace
	{
		/** @brief Main::RenderPlayerView's call of Main::ClearMasks (SE 100410, AE 107128), in first person only. */
		std::uintptr_t ClearMasksSite() { return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x8BE, 0x8CE, 0x8EB); }

		/**
		* @brief Main::ClearMasks registers the first-person list culling process's entries into the first-person accumulator, unhides
		* the first-person root and sets the accumulator's +0x160. Native does not make it: the list cull does not run there (so the list
		* is empty), nothing draws from the accumulator, and Main::RenderPlayerView unhides the root just before.
		*/
		struct ClearMasks
		{
			static void thunk()
			{
				if (!::RenderGraph::Engine::Native::Active())
					func();
			}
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
		if (Extensions::ViewRegistered(kView))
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
		HookSites::RequireCall("RenderDepth's first-person draw", REL::Offset(Address::kDepthFirstPersonDraw).address());
		HookSites::RequireCall("Main::RenderFirstPersonView's accumulator render", REL::Offset(Address::kFirstPersonViewDraw).address());
		HookSites::RequireSkippingCall("Main::RenderPlayerView's call of Main::ClearMasks", ClearMasksSite(), "in native mode");
	}

	void InstallHooks(Api::InstallContext& a_context)
	{
		colourRender = a_context.FindTrigger("fp.colour-render");
		// Always installed. They chain onto whatever the calls already hold.
		stl::write_thunk_call<RenderDepth_FirstPersonDraw>(REL::Offset(Address::kDepthFirstPersonDraw).address());
		stl::write_thunk_call<RenderFirstPersonView_Draw>(REL::Offset(Address::kFirstPersonViewDraw).address());
		stl::write_thunk_call<ClearMasks>(ClearMasksSite());
	}
}
