#include "Engine.h"

#include "Schedule.h"
#include "Features/DrawcallLimitFix/Diagnostics/Engine/Registrations.h"
#include "Features/DrawcallLimitFix/Diagnostics/Engine/ReleaseGuard.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineReadWindow.h"
#include "Features/DrawcallLimitFix/Core/Engine/WindowWriters.h"
#include "Features/DrawcallLimitFix/Core/Settings/Toggles.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"

// The engine area's report lines, except the primary cull's.

namespace DCLF::Reports
{
	std::string EngineReadWindowLine()
	{
		// Scene work accesses without a lease. Any is a defect.
		const auto c = EngineReadWindow::Take();
		if (!c.any)
			return {};
		// The cell animations job's waits for the frame's sampling inside the window, and its suspensions.
		std::string writers;
		if (WindowWriters::Installed()) {
			const auto w = WindowWriters::Take();
			const auto job = [](const char* a_name, const WindowWriters::Counters::Job& a_job) {
				return fmt::format("{} {} updates, {} waited for the frame values' sampling ({} us in all, max {} us)", a_name, a_job.runs, a_job.waited, a_job.waitedUs,
					a_job.waitedMaxUs);
			};
			writers = fmt::format("; {}; {}; {} suspensions, {} of them waited for items in flight ({:.0f} us in all, max {:.0f} us)", job("cell animations", w.cellAnimations),
				job("animated cell objects", w.animatedObjects), c.suspends, c.suspendsWaited, c.suspendWaitedUs, c.suspendWaitedMaxUs);
		}
		// Each user with leases: granted, refused (window closed / suspended by a writer), the intervals (close to close) with a
		// refusal, those with no lease granted, and the longest run of those. A run that keeps growing is work that never gets done.
		std::string users;
		for (std::size_t u = 0; u < EngineReadWindow::kLeaseUsers; ++u) {
			const auto& user = c.users[u];
			if (!user.granted && !user.refusedClosed && !user.refusedSuspended)
				continue;
			users += fmt::format("{}{} {} granted, {} refused ({} closed, {} suspended), {} intervals refused, {} starved, longest {}", users.empty() ? "" : ", ",
				EngineReadWindow::kLeaseUserNames[u], user.granted, user.refusedClosed + user.refusedSuspended, user.refusedClosed, user.refusedSuspended,
				user.intervalsRefused, user.intervalsStarved, user.longestStarved);
		}
		// Where the sampling job was at each close, and its hops (means over the timed closes).
		std::string sampling;
		if (const auto timed = c.sampleTimed) {
			const auto mean = [](double a_sum, std::uint64_t a_n) { return a_n ? a_sum / static_cast<double>(a_n) : 0.0; };
			sampling = fmt::format(
				"; sampling at the close: {} done before, {} running ({:.0f} us waited a close), {} not started ({:.0f} us waited a close); sampling hops (us, mean / max over {}): "
				"kick to start {:.0f} / {:.0f} ({} over 500), start to chain turn {:.0f} / {:.0f}, turn to sampled {:.0f} / {:.0f}, kick to close {:.0f}; "
				"run by the closing thread: {} ({:.0f} us a run), {} leases",
				c.sampledBefore.closes, c.runningAtClose.closes, mean(c.runningAtClose.waitedUs, c.runningAtClose.closes), c.queuedAtClose.closes,
				mean(c.queuedAtClose.waitedUs, c.queuedAtClose.closes), timed, mean(c.kickToStartUs, timed), c.kickToStartMaxUs, c.kickToStartOver500Us,
				mean(c.startToTurnUs, timed), c.startToTurnMaxUs, mean(c.turnToSampledUs, timed), c.turnToSampledMaxUs, mean(c.kickToCloseUs, timed),
				c.ranAtClose, mean(c.ranAtCloseUs, c.ranAtClose), c.windowJobLeases);
		}
		return fmt::format(
			"[DCLF] engine-read window: {} closes, {} of them waited for the frame values' sampling ({:.1f} us in all, max {:.1f} us), {} for items in flight "
			"({:.1f} us in all, max {:.1f} us){}{}; "
			"{} leases refused (work left for the next window); leases by user: {}; main-thread leases {}{}; render-side job leases {}{}; scene work engine accesses "
			"without a lease {}{}{}",
			c.closes, c.samplingWaits, c.samplingWaitedUs, c.samplingWaitedMaxUs, c.closesWaited, c.waitedUs, c.waitedMaxUs, writers, sampling, c.refused,
			users.empty() ? "none" : users, c.mainThreadLeases, c.mainThreadLeases ? " <- RENDER-SIDE LEASE" : " <- OK",
			c.renderSideJobLeases, c.renderSideJobLeases ? " <- RENDER-SIDE LEASE" : " <- OK",
			c.unleased, c.unleased ? " <- LANE ENGINE ACCESS; first: " : " <- OK", c.unleasedFirst ? c.unleasedFirst : "");
	}

	std::string ReleaseGuardLine()
	{
		if (!ReleaseGuard::Installed())
			return {};
		const auto c = ReleaseGuard::Take();
		return fmt::format("[DCLF] release guard (T6b3e, CS_DCLF_RELEASE_GUARD): engine objects' last releases on DCLF's threads: scene lane {}, executor/pool {} "
						   "({} without a class name){}{}{}{}",
			c.lane, c.pool, c.unnamed, c.lane || c.pool ? " <- LANE ENGINE RELEASE; first: " : " <- OK", c.first ? c.first : "", c.lane || c.pool ? ", last: " : "",
			(c.lane || c.pool) && c.last ? c.last : "");
	}
}
