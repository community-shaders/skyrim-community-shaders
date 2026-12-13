// The world's and the menu scenes' shadow masks: their clear, and the draws computed from the shadow lights (ShadowMaskNative.cpp) run at
// the anchor. Render thread.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Snapshot/EngineReads.h"

#include "Globals.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/Native/RenderDepth.h"
#include "RenderGraph/Engine/Skeleton/Skeleton.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "State.h"
#include "Utils/Logging.h"
#include "Utils/VersionedRelocation.h"

#include <format>
#include <string>
#include <vector>

namespace DCLF::Features::ShadowMask
{
	namespace
	{
		/** @brief Hands a built run to the anchor, or keeps its owners when it has no draw. */
		void SubmitMaskRun(std::shared_ptr<Run> a_run)
		{
			if (a_run->draws.empty()) {
				ShadowMaskDraws::Keep(std::move(a_run->owners));
			} else {
				DCLF_ZONE("CS.DCLF.ShadowMask.Submit");
				ShadowMaskDraws::Submit(std::move(a_run));
			}
		}

		/** @brief Main::RenderPlayerView's call of Main::RenderShadowMasks (SE 100422, AE 107140). */
		struct RenderShadowMasks
		{
			// CS's frame does Main::RenderShadowMasks' work itself; the engine's function is not entered.
			static void thunk(bool) { ::RenderGraph::Engine::Native::RenderShadowMasks(); }
			static inline REL::Relocation<decltype(thunk)> func;
		};

		std::uintptr_t RenderShadowMasksSite() { return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x39C, 0x39C, 0x3BA); }
	}

	void DrawWorldMasks(const float a_clear[4])
	{
		DCLF_ZONE("CS.DCLF.ShadowMask.Native");
		static Util::ReasonLog skipped("[DCLF] shadow mask: the world masks are only cleared");
		Family::BeginBatch();
		// SetCurrentRenderTarget(0, kSHADOW_MASK, SRTM_CLEAR) with the clear colour RenderShadowMasks set: the clear lands before the
		// anchor's run.
		if (!::RenderGraph::Engine::Skeleton::ClearColour(RE::RENDER_TARGET::kSHADOW_MASK, a_clear))
			skipped.Report("the skeleton did not take kSHADOW_MASK's clear");
		// Until a revision registers the client, the masks are not drawn.
		if (!ShadowMaskDraws::Available() || !ShadowMaskDraws::CanTake(View::World)) {
			skipped.Report("the family cannot take them yet");
			return;
		}
		auto run = std::make_shared<Run>();
		run->view = View::World;
		// The light set the render half adopted. Its lights gave their maps back on the game side once it was made.
		static const Shadows::Native::LightSet kNoSet;
		const auto* set = Shadows::Native::RenderSet();
		const auto& lights = set ? *set : kNoSet;
		std::string why;
		if (!Native::Build(View::World, *run, lights.lights, lights.mask, lights.sun, why))
			::RenderGraph::Fatal("shadow masks", std::format("native's world masks cannot be built: {}", why));
		WatchSun(set, *run);
		TraceSun(set, *run);
		// Volumetric Shadows, Exponential Height Fog and Skylighting take the sun's cascades at the mask draw.
		if (auto* sun = Native::SunMap(lights.lights))
			globals::state->OnShadowMaskDraw(sun);
		SubmitMaskRun(std::move(run));
	}

	void DrawMenuMasks(const RE::NiPoint3& a_eye)
	{
		DCLF_ZONE("CS.DCLF.ShadowMask.Native");
		Family::BeginBatch();
		// SetCurrentRenderTarget(0, kSHADOW_MASK, SRTM_CLEAR): each light then writes its own channel, the only one its passes read.
		constexpr float kClear[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
		if (!::RenderGraph::Engine::Skeleton::ClearColour(RE::RENDER_TARGET::kSHADOW_MASK, kClear))
			::RenderGraph::Fatal("shadow masks", "kSHADOW_MASK's clear at a native menu scene render was not taken");
		if (!ShadowMaskDraws::Available() || !ShadowMaskDraws::CanTake(View::Menu))
			return;
		auto run = std::make_shared<Run>();
		run->view = View::Menu;
		// A menu scene renders where its lights are kept: they are read here.
		const auto* node = Native::MenuSceneNode();
		const auto lights = Shadows::Native::ReadLights(node);
		std::string why = node ? "" : "no shadow scene node";
		if (!node || !Native::Build(View::Menu, *run, lights, Shadows::Native::ReadMaskSettings(), Native::ReadSun(), why, &a_eye))
			::RenderGraph::Fatal("shadow masks", std::format("a native menu scene's masks cannot be built: {}", why));
		SubmitMaskRun(std::move(run));
	}

	void PreflightHooks()
	{
		if (!Enabled())
			return;
		HookSites::RequireSkippingCall("Main::RenderPlayerView's shadow masks call", RenderShadowMasksSite(), "in graph mode");
	}

	void InstallHooks()
	{
		stl::write_thunk_call<RenderShadowMasks>(RenderShadowMasksSite());
		Family::AddSetup("shadow mask", [] { return ShadowMaskDraws::Setup(); });
	}
}
