// The occlusion maps' report lines under CS_DCLF_STATS: each map DCLF drew or left empty, and the maps' render-thread time.

#include "Features/DrawcallLimitFix/Features/OcclusionMaps/OcclusionMaps.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::OcclusionMaps
{
	namespace
	{
		void Lines(std::uint32_t)
		{
			// The shadow counters are reset right after this point (Reports::Stats); the driver's frames are taken here.
			const auto& shadow = IndirectDraws::Get().GetShadowStats();
			const auto frames = FrameDriver::Get().TakeOcclusionFrames();
			for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
				if (shadow.occlusionDrawn[v] || shadow.occlusionNotReady[v] || frames.empty[v])
					logger::info(
						"[DCLF] {} occlusion: DCLF drew {} maps in the shadow epoch ({} of the set's occluders, last), {} taken it could not draw, {} left "
						"empty; {} frames drawn while occluders were still joining (left out until members; {} now)",
						Extensions::OcclusionMapOf(v).report, shadow.occlusionDrawn[v], shadow.occlusionInputs[v], shadow.occlusionNotReady[v],
						frames.empty[v], frames.joining[v], frames.lacking[v]);
			if (shadow.occlusionEpochs)
				logger::info("[DCLF] occlusion maps: in {} shadow epochs, render thread {:.3f} ms per epoch (their latches)", shadow.occlusionEpochs,
					shadow.occlusionMs / shadow.occlusionEpochs);
		}
	}

	void RegisterReport(Api::InstallContext& a_context)
	{
		a_context.RegisterReportLines({ .name = "occlusion maps", .point = Api::ReportPoint::ShadowViews, .lines = &Lines });
	}
}
