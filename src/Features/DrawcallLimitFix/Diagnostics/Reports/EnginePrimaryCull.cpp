#include "Engine.h"

#include "Schedule.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Reports.h"
#include "Features/DrawcallLimitFix/Diagnostics/Engine/PrimaryCullView.h"
#include "Features/DrawcallLimitFix/Diagnostics/Observation.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ShadowViews.h"
#include "Features/DrawcallLimitFix/Core/Handoff/WholeCull.h"
#include "Features/DrawcallLimitFix/Core/Scene/Coordinator/Coordinator.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"

#include <ranges>

namespace DCLF::Reports
{
	namespace
	{
		// Entries with engine-drawn parts the engine culled per frame, from the last primary cull lines.
		double mixedPerFrame = 0.0;

		/** @brief The scene lists line's filter part. Why entries stay in the lists, and the filter's deltas. */
		std::string ListReasons(const PrimaryCull::ListCounters& a_l)
		{
			const double frames = std::max<double>(static_cast<double>(a_l.reasonFrames), 1.0);
			std::string reasons;
			for (std::size_t r = 1; r < a_l.keptBy.size(); ++r)
				reasons += fmt::format("{}{:.0f} {}", reasons.empty() ? "" : ", ", a_l.keptBy[r] / frames, PrimaryCull::kListReasonNames[r]);
			return fmt::format("entries per filtered frame: {:.0f} left out, kept in the lists: {}; filter deltas: {} entries judged, {} roots inserted, {} erased; kept frames applying "
							   "a delta {} ({} roots taken out, {} put back), {} rebuilt instead",
				a_l.keptBy[0] / frames, reasons, a_l.filterJudged, a_l.filterInserted, a_l.filterErased, a_l.deltaKept, a_l.deltaOut, a_l.deltaIn, a_l.deltaRebuilt);
		}

		/** @brief The scene lists line. */
		void SceneListsLine()
		{
			const auto l = PrimaryCull::Get().TakeListCounters();
			const double toMs = MsPerTick();
			const bool bad = l.unexcluded != 0;
			logger::info("[DCLF] scene lists: {} frames: {} kept, {} built by DCLF ({} late; by cause: {} structure or hidden ({}), {} filter, {} globals, {} not DCLF's), {} the engine's ({} not keepable: {}; {} filtered); "
						 "per DCLF build {:.0f} entries ({:.3f} ms), {:.0f} DCLF roots left out a build or filtered frame; filter sets built {} (not published: {} toggled off, {} occlusion maps native, {} snapshot not current, {} no exclusion); "
						 "put back for an occlusion map the engine drew on {} frames ({} detached roots left out); filtered frames without the sun's exclusion {}, members lost while out {}; {}{}",
				l.frames, l.kept, l.rebuilt, l.lateRebuilds, l.rebuildStructure,
				fmt::format("events: {} object root children, {} category nodes, {} roots ({} applied: {} added, {} removed, {} rebuilt), {} hidden bits", l.structureBy[0],
					l.structureBy[1], l.structureBy[2], l.eventsApplied, l.eventsAdded, l.eventsRemoved, l.eventsRebuilt, l.structureBy[3]),
				l.rebuildFilter, l.rebuildWitness, l.rebuildDirty, l.engineFrames, l.notKeepable,
				fmt::format("{} no hidden events or call site, {} scene, {} not unbound space, {} interior, {} scene children", l.notKeepableBy[0], l.notKeepableBy[1],
					l.notKeepableBy[2], l.notKeepableBy[3], l.notKeepableBy[4]),
				l.filtered, l.rebuilt ? double(l.rebuildEntries) / l.rebuilt : 0.0, l.rebuilt ? l.rebuildTicks * toMs / l.rebuilt : 0.0,
				(l.rebuilt + l.filtered) ? double(l.removed) / double(l.rebuilt + l.filtered) : 0.0, l.built, l.notToggled, l.noOcclusion, l.notCurrent,
				l.noExclusion, l.restored, l.restoreDetached, l.unexcluded,
				l.lostWhileOut,
				ListReasons(l), bad ? " <- LIST FILTER" : " <- OK");
		}

		/**
		 * @brief What the engine's culls still visit of the entries DCLF lists. A whole entry is reached by no engine cull.
		 * Every other entry keeps the engine's culls, and each class is named.
		 */
		void CullsOffLine()
		{
			using View = Diagnostics::PrimaryCullView;
			const auto& cut = View::Cut();
			if (!cut.candidates)
				return;
			std::uint64_t whole = 0, mixed = 0, waiting = 0, walked = 0, rejected = 0, sunKept = 0;
			ankerl::unordered_dense::map<const char*, std::pair<std::uint64_t, const RE::NiAVObject*>> reasons;
			std::string mixedFirst;
			std::uint32_t mixedNamed = 0;
			Api::ShadowListExclusion exclusion;
			Extensions::ListExclusion(exclusion);
			const bool exclusionCurrent = exclusion.held && exclusion.candidates == cut.candidates.get() && exclusion.excluded.size() >= cut.plans.size();
			const auto nameOf = [](const RE::NiAVObject* a_node) { return a_node && a_node->name.c_str() ? a_node->name.c_str() : ""; };
			for (std::uint32_t e = 0; e < cut.plans.size(); ++e) {
				if (!cut.roots[e])
					continue;
				if (View::Rejected(e)) {
					++rejected;
					auto& reason = reasons[cut.rejectReason[e] ? cut.rejectReason[e] : "?"];
					if (!reason.first++)
						reason.second = cut.roots[e];
					continue;
				}
				if (cut.mixed[e]) {
					++mixed;
					if (mixedNamed++ < 6)
						mixedFirst += fmt::format("{}'{}' by {}", mixedFirst.empty() ? "" : ", ", nameOf(cut.roots[e]), cut.mixedBy[e]);
				} else if (!cut.admitted[e]) {
					++waiting;
				} else if (cut.walk[e]) {
					++walked;
				} else {
					++whole;
					sunKept += exclusionCurrent && !exclusion.excluded[e] ? 1 : 0;
				}
			}
			std::vector<std::pair<const char*, std::pair<std::uint64_t, const RE::NiAVObject*>>> sorted(reasons.begin(), reasons.end());
			std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
			std::string reasonText;
			for (std::size_t i = 0; i < std::min<std::size_t>(sorted.size(), 8); ++i)
				reasonText += fmt::format("{}{} {} (e.g. '{}')", i ? ", " : "", sorted[i].second.first, sorted[i].first, nameOf(sorted[i].second.second));
			logger::info("[DCLF] culls off (T7f item 8): of {} candidate entries {} whole (no engine cull visits them; {} the sun's exclusion "
						 "leaves in the cascades), the engine's culls keep {} mixed, {} waiting for admission, {} walked for an unbound member, {} rejected; rejected by "
						 "the OnVisible the cut cannot stand for: {}; mixed first: {}",
				cut.candidates->Count(), whole, exclusionCurrent ? fmt::format("{}", sunKept) : std::string("?"), mixed, waiting,
				walked, rejected, reasonText.empty() ? "none" : reasonText, mixedFirst.empty() ? "none" : mixedFirst);
		}
	}

	void PrimaryCullLines(std::uint32_t a_frame)
	{
		using View = Diagnostics::PrimaryCullView;
		auto& cull = PrimaryCull::Get();
		if (!cull.Installed() || !Due(a_frame))
			return;
		// The counters stand until a window with frames reports them.
		if (!View::CutFrames())
			return;
		// Views the engine culled whole while DCLF draws them, which DCLF does not cover yet.
		if (const auto whole = WholeCull::Line(); !whole.empty())
			logger::warn("{}", whole);
		const auto s = cull.TakeCutCounters();
		const double toMs = MsPerTick();
		const double applied = std::max<double>(static_cast<double>(s.appliedFrames), 1.0);
		logger::info("[DCLF] primary exclusion: applied on {} of {} frames ({} without candidates, {} preconditions), {:.1f} entries planned again a frame as their candidates moved ({} pool gatherings); per frame {:.0f} eligible entries reached, "
					 "{:.0f} stood in for ({:.0f} walked, {:.0f} of them in view), {:.1f} cross-fading LOD (stood in), {:.1f} not yet admitted ({:.1f} admitted); {:.0f} members in view, {:.1f} not bound yet (the engine's), "
					 "{:.1f} bound but not in the set (the engine's), {:.1f} hidden;  {:.1f} owned geometries left out of the engine's registration; "
					 "{:.0f} of the engine's members in view registered by it; switches: {:.1f} entries culled by the engine (stale child), {:.0f} members unselected, selection read from every switch on {} frames and from {} events' entries; render thread: prepare {:.3f} ms, after the jobs {:.3f} ms; plans: {} spliced from the candidates, {} of them rejected for a node the mirror had no record of",
			s.appliedFrames, s.frames, s.skippedStale, s.skippedPreconditions, double(s.entriesPlanned) / applied, s.compactions, s.seen / applied, s.skipped / applied, s.walked / applied, s.visibleEntries / applied,
			s.notSettled / applied, s.notAdmitted / applied, s.admittedNow / applied, s.members / applied, s.unbound / applied,
			s.undrawable / applied, s.hiddenSkipped / applied, s.excluded / applied,
			s.engineMembers / applied, s.switchStale / applied, s.unselected / applied, s.liveAll, s.liveEntries, s.prepareTicks * toMs / applied, s.afterTicks * toMs / applied,
			s.plansSpliced, s.plansUnrecorded);
		// The membership, registration and resident lines come from the coordinator's pass.
		SceneListsLine();
		CullsOffLine();
		Extensions::ReportLinesAt(Api::ReportPoint::PrimaryCull, a_frame);
		Extensions::ReportLinesAt(Api::ReportPoint::PrimaryCullSources, a_frame);
		mixedPerFrame = s.mixed / applied;
		Extensions::ReportLinesAt(Api::ReportPoint::PrimaryCullParity, a_frame);
		Extensions::ReportLinesAt(Api::ReportPoint::PrimaryCullLast, a_frame);
	}

	double CutMixedPerFrame()
	{
		return mixedPerFrame;
	}
}
