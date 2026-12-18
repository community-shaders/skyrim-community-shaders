#include "Engine.h"

#include "Features/DrawcallLimitFix/Core/Extensions/Reports.h"
#include "Features/DrawcallLimitFix/Core/Handoff/EntryOwnership.h"
#include "Features/DrawcallLimitFix/Core/Observe/Observation.h"
#include "Features/DrawcallLimitFix/Core/Observe/ReportSchedule.h"

namespace DCLF::Reports
{
	void EntryOwnershipLines(std::uint32_t a_frame)
	{
		auto& ownership = EntryOwnership::Get();
		if (!ownership.Installed() || !Due(a_frame))
			return;
		if (const auto counters = ownership.TakeCounters()) {
			const auto& c = *counters;
			std::uint64_t rejected = 0;
			std::string reasons;
			for (std::size_t i = 0; i < c.rejected.size(); ++i) {
				const auto& rejection = c.rejected[i];
				rejected += rejection.entries;
				if (i < 8)
					reasons += fmt::format("{}{} {} (e.g. '{}')", i ? ", " : "", rejection.entries, rejection.reason, rejection.first);
			}
			logger::info(
				"[DCLF] entry ownership: {} candidate entries: {} owned, {} waiting for a member to draw, {} rejected ({}); {} admitted, {} plans taken "
				"({} with a node without a mirror record), {} pool gatherings, switches read whole on {} frames and from {} events' entries; updated on {} of {} "
				"frames, {:.3f} ms a frame",
				c.entries, c.owned, c.waiting, rejected, reasons.empty() ? "none" : reasons, c.admitted, c.plans, c.plansUnrecorded, c.compactions, c.switchesReadWhole,
				c.switchEntriesRead, c.updatedFrames, c.frames, c.ticks * MsPerTick() / std::max<double>(static_cast<double>(c.updatedFrames), 1.0));
		}
		Extensions::ReportLinesAt(Api::ReportPoint::EntryOwnership, a_frame);
	}
}
