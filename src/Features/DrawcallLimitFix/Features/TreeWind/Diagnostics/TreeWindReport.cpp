// Tree wind's report lines under CS_DCLF_STATS: the tree animation list and the tree list's loop, the tree table, and the object LOD tree shapes' wind.

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeAnimation.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindTables.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <string>

namespace DCLF::Features::TreeWind
{
	namespace
	{
		/** @brief The tree animation list's line. */
		std::string TreeAnimationLine()
		{
			const auto s = TreeAnimation::Take();
			if (!s.installed)
				return fmt::format("[DCLF] tree animation list: off (not installed without the entry ownership): {} on the list (the manager's last update {:.3f} ms)", s.listed, s.updateMs);
			const auto text = fmt::format(
				"[DCLF] tree animation list: {} on the list, {} owned trees off it (the manager's last update {:.3f} ms); {} syncs: {} taken off, {} put back; engine: {} adds ({} taken off again), {} removes of trees off the list, {} clears; "
				"tree list (T7b5 fix): {} owned BSTreeNodes, {} loops given DCLF's verdicts: {} in / {} out (replacing the engine's {} stale / {} in / {} out), {} without a multibound",
				s.listed, s.held, s.updateMs, s.syncs, s.takenOff, s.putBack, s.engineAdds, s.takenOffAgain, s.engineRemoves, s.clears, s.ownedTrees, s.treeLoops, s.treesIn, s.treesOut, s.replaced[0], s.replaced[1], s.replaced[2],
				s.noMultiBound);
			// With CS_DCLF_TREE_LIST_ALL: every BSTreeNode DCLF lists.
			const auto wideText = !ListAll() ? std::string() : fmt::format(
				"; every BSTreeNode (T7f; CS_DCLF_TREE_LIST_ALL): {} in / {} out written (replacing the engine's {} stale / {} in / {} out); against the engine's {} same, {} DCLF's in "
				"and the engine's out, {} DCLF's out and the engine's in, {} the engine's stale; aside {} without DCLF's verdict, {} without a multibound",
				s.wideIn, s.wideOut, s.wideReplaced[0], s.wideReplaced[1], s.wideReplaced[2], s.drySame, s.dryInOut, s.dryOutIn,
				s.dryStale, s.wideNoVerdict, s.wideNoMultiBound);
			return text + wideText;
		}

		/** @brief The tree table's line: the trees TreeWindCS clocks, and the members drawing the nodeless entry (no clock, no sway). */
		std::string TreeTableLine()
		{
			const auto c = LastTableCounts();
			return fmt::format("[DCLF] tree table: {} trees clocked, {} members under one, {} nodeless members", c.trees, c.members, c.nodeless);
		}

		void Lines(std::uint32_t)
		{
			logger::info("{}", TreeAnimationLine());
			logger::info("{}", TreeTableLine());
			logger::info("{}", LodWindLine());
		}
	}

	void RegisterReport(Api::InstallContext& a_context)
	{
		a_context.RegisterReportLines({ .name = "tree-wind", .point = Api::ReportPoint::EntryOwnership, .lines = &Lines });
	}
}
