// The shadow epoch's frame points, called by Core's FrameDriver: the shadow views' coverage, the shadow frame, the occlusion maps' readiness, and the shadow epoch under shadow-maps.after.

#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"

#include "SceneRenderer/Extensions/Triggers.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Features::Shadows::Engine
{
	namespace
	{
		// Render thread, after the install: the epoch's trigger.
		Api::TriggerId shadowMapsAfter;

		void BeforeViewCoverage() { IndirectDraws::Get().DecideShadowCoverage(); }

		void BeforeShadowMaps() { IndirectDraws::Get().BeginShadowFrame(); }

		std::uint32_t AfterShadowMaps(std::uint32_t a_maps)
		{
			Extensions::TriggerScope trigger(shadowMapsAfter);
			return IndirectDraws::Get().ExecuteShadowFrame(a_maps);
		}

		bool OcclusionReady(std::uint32_t a_map, std::string_view& a_missing) { return IndirectDraws::Get().OcclusionReady(a_map, a_missing); }
	}

	void RegisterShadowEpochs(Api::InstallContext& a_context)
	{
		shadowMapsAfter = a_context.FindTrigger("shadow-maps.after");
		a_context.RegisterShadowEpochs(
			{ .beforeViewCoverage = &BeforeViewCoverage, .beforeShadowMaps = &BeforeShadowMaps, .afterShadowMaps = &AfterShadowMaps, .occlusionReady = &OcclusionReady });
	}
}
