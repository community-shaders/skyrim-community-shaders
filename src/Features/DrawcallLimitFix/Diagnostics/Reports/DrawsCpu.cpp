#include "Draws.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Snapshot/ViewBatches.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Utils/ThreadSide.h"

namespace DCLF::Reports
{
	std::string CpuPipelineLine()
	{
		const auto w = Direct::TakeWindowCounters();
		if (!w.frames)
			return {};
		const std::uint32_t renderWaits = ThreadSide::TakeRenderWaits();
		const double n = static_cast<double>(w.frames);
		std::string views;
		for (std::size_t v = 0; v < Direct::kViewTypes; ++v) {
			if (!w.sum.batches[v])
				continue;
			views += fmt::format("{}{} {:.0f} us, {:.1f} batches, {:.0f} drawn, {:.3f}M triangles", views.empty() ? "" : "; ", CpuViewName(v), w.sum.cullUs[v] / n,
				w.sum.batches[v] / n, w.sum.drawn[v] / n, w.sum.viewIndices[v] / n / 3.0e6);
		}
		static constexpr const char* kSiteNames[] = { "shadow", "depth", "colour", "forward", "first person", "water mask", "water surface" };
		static_assert(std::size(kSiteNames) == static_cast<std::size_t>(Direct::Site::kCount));
		std::string sites, empty;
		for (std::size_t site = 0; site < std::size(kSiteNames); ++site) {
			if (!w.sum.siteRuns[site])
				continue;
			sites += fmt::format("{}{} {:.0f} us ({} recordings, {} drew nothing, {:.3f}M triangles a frame)", sites.empty() ? "" : ", ", kSiteNames[site],
				w.sum.recordUs[site] / n, w.sum.siteRuns[site], w.sum.siteEmpty[site], w.sum.indices[site] / n / 3.0e6);
			if (w.sum.siteEmpty[site] == w.sum.siteRuns[site])
				empty += fmt::format(" <- {} DREW NOTHING", kSiteNames[site]);
		}
		const std::string calls = fmt::format("a frame's calls: {:.0f} draws, {:.0f} indirect draws, {:.0f} pushes, {:.0f} pipeline binds ({:.0f} of the pipeline bound); CPU a frame: render thread {:.0f} us ({:.0f}%)", [&] { double d = 0; for (auto v : w.sum.drawn) d += v; return d / n; }(), w.sum.indirects / n, w.sum.pushes / n, w.sum.binds / n, w.sum.sameBinds / n, w.renderBusyUs / n, w.wallUs > 0.0 ? 100.0 * w.renderBusyUs / w.wallUs : 0.0);
		return fmt::format(
			"[DCLF] [CPU] {} frames, batches of {} lanes; a frame's cull (pool) by view: {}; record by site: {}; {}; "
			"{} recording waits for a batch, {:.1f} geometry slots a frame changed since their set (not drawn){}",
			w.frames, Direct::kBatchLanes, views.empty() ? "none" : views,
			sites.empty() ? "none" : sites, calls, w.sum.waits,
			w.sum.staleGeometry / n,
			(w.forwardSkipped ? fmt::format(", {} forward epochs without a cull frame <- FORWARD SKIPPED", w.forwardSkipped) : std::string()) +
				(w.sum.unsortedForward ? fmt::format(", {} forward sorts without sort rows <- FORWARD UNSORTED", w.sum.unsortedForward) : std::string()) +
				(renderWaits ? fmt::format(", {} waits on the render thread for frame jobs <- RENDER THREAD WAITED", renderWaits) : std::string()) +
				(w.focusMarkFrames ? fmt::format(", focus marks in {} frames ({:.1f} targets a frame, {} GPU-driven frames without a cull frame{})", w.focusMarkFrames,
										 static_cast<double>(w.focusMarkViews) / w.focusMarkFrames, w.focusMarksSkipped, w.focusMarksSkipped ? " <- FOCUS MARKS SKIPPED" : "") :
									 std::string()) +
				empty);
	}
}
