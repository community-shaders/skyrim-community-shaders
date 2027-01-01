#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Engine/ShadowEngineAddresses.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "Snapshot/EngineReads.h"
#include "Utils/VersionedRelocation.h"

namespace DCLF::Features::Shadows::Engine
{
	namespace
	{
		/** @brief Main::Draw's call of CalculateAndDrawShadowCasterLights (AE 36559+0x1c4). */
		struct CalculateAndDrawShadowCasterLights
		{
			static void thunk(RE::NiCamera*)
			{
				// What the selection reads of the engine is a capture.
				const Snapshot::EngineReads::CaptureScope capture;
				Native::SelectCasters();
				Native::CaptureSet();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallCasterHooks()
	{
		const auto base = REL::Module::get().base();
		if (const auto site = base + Address::kCastersCallSite; !Util::VersionedRelocation::IsCallTo(site, base + Address::kCalculateAndDrawShadowCasterLights))
			logger::info("[DCLF] shadow casters: Main::Draw's shadow caster lights call is hooked by {}; DCLF's selection takes its place", HookSites::BranchTargetModule(site));
		stl::write_thunk_call<CalculateAndDrawShadowCasterLights>(base + Address::kCastersCallSite);
		logger::info("[DCLF] shadow casters: the shadow lights' selection call hooked");
	}

	void PreflightCasterHooks()
	{
		HookSites::RequireSkippingCall("Main::Draw's shadow caster lights call", REL::Module::get().base() + Address::kCastersCallSite, "where CS drives the frame");
	}
}
