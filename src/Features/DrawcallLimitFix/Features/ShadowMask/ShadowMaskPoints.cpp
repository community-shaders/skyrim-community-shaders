#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "Utils/Zones.h"

#include "EnginePorts/Skeleton/Skeleton.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Features/DrawcallLimitFix/Native/RenderDepth.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "State.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <format>

namespace DCLF::Features::ShadowMask
{
	namespace
	{
		/** @brief Hands a built run to the anchor, or keeps its owners when it has no draw. */
		void SubmitMaskRun(std::shared_ptr<Run> a_run)
		{
			if (a_run->draws.empty()) {
				ShadowMaskDraws::Clients().Keep(std::move(a_run->owners));
			} else {
				DCLF_ZONE("CS.DCLF.ShadowMask.Submit");
				ShadowMaskDraws::Clients().Submit(std::move(a_run));
			}
		}

		void ClearMask(const float a_clear[4]) { ::RenderGraph::Engine::Skeleton::ClearColour(RE::RENDER_TARGET::kSHADOW_MASK, a_clear); }

		/** @brief Makes the run for a batch of a_view, or null when the batch is not taken. The mask is cleared either way, before the submit. */
		std::shared_ptr<Run> BeginMasks(View a_view)
		{
			if (!ShadowMaskDraws::Clients().CanTake(a_view))
				return nullptr;
			auto run = std::make_shared<Run>();
			run->view = a_view;
			return run;
		}

		/** @brief Main::RenderPlayerView's call of Main::RenderShadowMasks (SE 100422, AE 107140). */
		struct RenderShadowMasks
		{
			static void thunk(bool)
			{
				::RenderGraph::Engine::Native::RenderShadowMasks();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		std::uintptr_t RenderShadowMasksSite() { return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x39C, 0x39C, 0x3BA); }
	}

	void DrawWorldMasks(const float a_clear[4])
	{
		DCLF_ZONE("CS.DCLF.ShadowMask.Native");
		static const Shadows::Native::LightSet kNoSet;
		const auto* set = Shadows::Native::RenderSet();
		const auto& lights = set ? *set : kNoSet;
		auto run = BeginMasks(View::World);
		std::string why;
		std::uint32_t leftOut = 0;
		if (run && !Native::Build(View::World, *run, lights.lights, lights.mask, lights.sun, why, nullptr, &leftOut))
			::RenderGraph::Fatal("shadow masks", std::format("native's world masks cannot be built: {}", why));
		// Lighting takes an empty channel for full shadow. A local light without maps this frame, or whose program is still building, gets no
		// mask draw, so its channel starts lit. Only the build knows the latter, so the clear follows it.
		float clear[4];
		std::copy_n(a_clear, 4, clear);
		for (const auto& light : lights.lights)
			if (light.kind != Shadows::Native::LightKind::Directional && light.maskIndex < 4 &&
				((leftOut >> light.maskIndex & 1u) || !Shadows::Native::DrewMaps(light.light)))
				clear[light.maskIndex] = 1.0f;
		ClearMask(clear);
		if (!run)
			return;
		// Volumetric Shadows, Exponential Height Fog and Skylighting take the sun's cascades at the mask draw.
		if (Native::DrawsSun(lights.lights))
			globals::state->OnShadowMaskDraw();
		SubmitMaskRun(std::move(run));
	}

	void DrawMenuMasks(const RE::NiPoint3& a_eye)
	{
		DCLF_ZONE("CS.DCLF.ShadowMask.Native");
		constexpr float kClear[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
		ClearMask(kClear);
		auto run = BeginMasks(View::Menu);
		if (!run)
			return;
		const auto* node = Native::MenuSceneNode();
		const auto lights = Shadows::Native::ReadLights(node);
		std::string why = node ? "" : "no shadow scene node";
		if (!node || !Native::Build(View::Menu, *run, lights, Shadows::Native::ReadMaskSettings(), Native::ReadSun(), why, &a_eye))
			::RenderGraph::Fatal("shadow masks", std::format("a native menu scene's masks cannot be built: {}", why));
		SubmitMaskRun(std::move(run));
	}

	void PreflightHooks()
	{
		HookSites::RequireSkippingCall("Main::RenderPlayerView's shadow masks call", RenderShadowMasksSite(), "while CS draws the game");
	}

	void InstallHooks()
	{
		stl::write_thunk_call<RenderShadowMasks>(RenderShadowMasksSite());
		Family::AddSetup("shadow mask", &ShadowMaskDraws::Setup);
	}
}
