#include "Draws.h"

#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Snapshot/ViewBatches.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Utils/ThreadSide.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

// The CPU-driven pipeline's report line ([CPU]).

namespace DCLF::Reports
{
	std::string CpuPipelineLine()
	{
		const auto w = Direct::TakeWindowCounters();
		const std::uint32_t renderWaits = ThreadSide::TakeRenderWaits();
		if (!w.frames)
			return {};
		const double n = static_cast<double>(w.frames);
		const auto mode = ModeOf(FrameToggles());
		std::string views;
		for (std::size_t v = 0; v < Direct::kViewTypes; ++v) {
			if (!w.sum.batches[v])
				continue;
			views += fmt::format("{}{} {:.0f} us, {:.1f} batches, {:.0f} drawn, {:.3f}M triangles", views.empty() ? "" : "; ", CpuViewName(v), w.sum.cullUs[v] / n,
				w.sum.batches[v] / n, w.sum.drawn[v] / n, w.sum.viewIndices[v] / n / 3.0e6);
		}
		static constexpr const char* kSiteNames[] = { "shadow", "depth", "colour", "forward", "first person" };
		std::string sites, empty;
		for (std::size_t site = 0; site < std::size(kSiteNames); ++site) {
			if (!w.siteRuns[site])
				continue;
			sites += fmt::format("{}{} {:.0f} us ({} callbacks, {} drew nothing, {:.3f}M triangles a frame)", sites.empty() ? "" : ", ", kSiteNames[site],
				w.sum.recordUs[site] / n, w.siteRuns[site], w.siteEmpty[site], w.sum.indices[site] / n / 3.0e6);
			if (w.siteEmpty[site] == w.siteRuns[site])
				empty += fmt::format(" <- {} DREW NOTHING", kSiteNames[site]);
		}
		const std::string calls = fmt::format("a frame's calls: {:.0f} draws, {:.0f} indirect draws, {:.0f} pushes, {:.0f} pipeline binds ({:.0f} of the pipeline bound); threads' CPU a frame: render {:.0f} us ({:.0f}%), DXVK CS {:.0f} us ({:.0f}%)",
			[&] { double d = 0; for (auto v : w.sum.drawn) d += v; return d / n; }(), w.sum.indirects / n, w.sum.pushes / n, w.sum.binds / n, w.sum.sameBinds / n, w.renderBusyUs / n,
			w.wallUs > 0.0 ? 100.0 * w.renderBusyUs / w.wallUs : 0.0, w.csBusyUs / n, w.wallUs > 0.0 ? 100.0 * w.csBusyUs / w.wallUs : 0.0);
		return fmt::format("[DCLF] [CPU] {} frames, record {}, batches of {} lanes (the setting); a frame's cull (pool) by view: {}; record (DXVK's CS thread) by site: {}; {}; "
						   "{} callback waits for a batch, {} frame slot waits ({:.2f} ms), {} forward row waits, {:.1f} geometry slots a frame changed since their set (not drawn){}",
			w.frames, mode.record == Direct::RecordMode::Indirect ? "indirect" : "serial", Draws::BatchLanes(), views.empty() ? "none" : views,
			sites.empty() ? "none" : sites, calls, w.sum.waits, w.slotWaits, w.slotWaitMs, w.rowWaits,
			w.sum.staleGeometry / n,
			(w.forwardSkipped ? fmt::format(", {} forward epochs without a cull frame <- FORWARD SKIPPED", w.forwardSkipped) : std::string()) +
				(w.unsortedForward ? fmt::format(", {} forward sorts without sort rows <- FORWARD UNSORTED", w.unsortedForward) : std::string()) +
				(renderWaits ? fmt::format(", {} waits on the render thread for frame jobs <- RENDER THREAD WAITED", renderWaits) : std::string()) +
				(w.focusMarkFrames ? fmt::format(", focus marks in {} frames ({:.1f} targets a frame, {} GPU-driven frames without a cull frame{})", w.focusMarkFrames,
										 static_cast<double>(w.focusMarkViews) / w.focusMarkFrames, w.focusMarksSkipped, w.focusMarksSkipped ? " <- FOCUS MARKS SKIPPED" : "") :
									 std::string()) +
				empty);
	}
}
