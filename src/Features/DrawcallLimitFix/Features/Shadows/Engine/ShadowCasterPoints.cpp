// The hook on the engine's shadow-light selection call, in the driver's game half: CS selects the casters in its place, then DCLF lists
// the frame's shadow views.

#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Engine/ShadowEngineAddresses.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/EngineAccess/ShellState.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "Snapshot/EngineReads.h"
#include "Utils/NativeHooks.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Shadows::Engine
{
	namespace
	{
		/** @brief Main::Draw's call of CalculateAndDrawShadowCasterLights (AE 0x140644674). */
		struct CalculateAndDrawShadowCasterLights
		{
			static void thunk(RE::NiCamera*)
			{
				NativeHooks::Fired<CalculateAndDrawShadowCasterLights>();
				// The selection is game-side work (the driver's game half), so what it reads of the engine is a capture.
				const Snapshot::EngineReads::CaptureScope capture;
				Native::SelectCasters();
				FrameDriver::Get().ShadowCastersSelected();
				// The shadow maps' bookkeeping and the light set the render side draws from, once DCLF listed the views.
				Native::CaptureSet();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallCasterHooks()
	{
		const auto base = REL::Module::get().base();
		if (const auto site = base + Address::kCastersCallSite; !SceneRenderer::Engine::CallsTo(site, base + Address::kCalculateAndDrawShadowCasterLights))
			logger::info("[DCLF] shadow casters: Main::Draw's shadow caster lights call is hooked by {}; DCLF's selection takes its place", HookSites::BranchTargetModule(site));
		stl::write_thunk_call<CalculateAndDrawShadowCasterLights>(base + Address::kCastersCallSite);
		NativeHooks::Reached<CalculateAndDrawShadowCasterLights>();
		logger::info("[DCLF] shadow casters: the shadow lights' selection call hooked");
	}

	void PreflightCasterHooks()
	{
		HookSites::RequireSkippingCall("Main::Draw's shadow caster lights call", REL::Module::get().base() + Address::kCastersCallSite, "where CS drives the frame");
	}
}
