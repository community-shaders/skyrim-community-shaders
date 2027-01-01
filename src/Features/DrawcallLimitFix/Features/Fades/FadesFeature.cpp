#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "Features/DrawcallLimitFix/Features/Fades/Fades.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesInternal.h"
#include "Utils/Hash.h"

#include "Features/DrawcallLimitFix/Features/Fades/FadeRoots.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Shading/FrameGlobals.h"

#include <bit>

namespace SceneRenderer::Scene
{
	namespace
	{
		Api::EngineChannelId fadeSnaps, fadeAmounts;  // set at install, read-only after
	}

	Api::EngineChannelId FadeSnapsChannelId()
	{
		return fadeSnaps;
	}

	Api::EngineChannelId FadeAmountsChannelId()
	{
		return fadeAmounts;
	}
}

namespace DCLF::Features::Fades
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			// The family must come after TreeWind's trees, and the component last of all components.
			RegisterScene(a_context);
			RegisterEngine(a_context, Scene::fadeSnaps, Scene::fadeAmounts);
			RegisterRender(a_context);
			RegisterTicketPart(TicketPart::Fades, &FadeState::TakeTicketPart);
			RegisterDiagnostics(a_context);
			// Last, so the writer stores run after the other observers at Main::Update's entry.
			RegisterWriters(a_context);
		}
	}

	Api::Feature Feature()
	{
		return { .name = "fades", .install = &Install, .earlyHooks = &InstallEarlyHooks, .preflight = &PreflightWriters };
	}
}

namespace SceneRenderer::Api
{
	TableFamilyId RootStatesFamily() { return Scene::FadeRootFamilyId(); }

	void ViewRootStates(const void* a_columns, RootListView& a_out) { Scene::ViewFadeRoots(a_columns, a_out); }

	// Trees also get the height test.
	RootTests TestRoot(const SceneCapture::NodeRecord& a_node)
	{
		return { DCLF::Features::Fades::FadeDistanceOf(a_node), (a_node.kind & SceneCapture::kKindTree) != 0 };
	}

	// The globals FadeDistanceOf reads. The order is part of MembershipWitness's value.
	void MixRootGlobals(const FrameGlobals& a_globals, std::uint32_t& a_witness)
	{
		const auto& g = a_globals;
		const auto mix = [&](std::uint32_t a_value) { a_witness = (a_witness ^ a_value) * Util::Fnv1a32::kPrime; };
		mix(g.fadesOn | (g.fadeLodUpdates << 8) | (g.fadeSpecialA == g.fadeSpecialB ? 0x10000u : 0u));
		mix(std::bit_cast<std::uint32_t>(g.fadeDistanceMult));
		mix(std::bit_cast<std::uint32_t>(g.fadeOutThreshold));
		mix(std::bit_cast<std::uint32_t>(g.fadeDefaultScale));
		for (std::uint32_t type = 0; type < 13; ++type)
			mix(std::bit_cast<std::uint32_t>(g.fadeTypeDivisors[type]));
	}

	void KickRootWriteBack() { DCLF::Features::Fades::KickFadeWriteBack(); }

	void LatchRootGlobals(float (&a_eye)[4], float (&a_treeHeight)[2]) { DCLF::FadeState::LatchGlobals(a_eye, a_treeHeight); }
}
