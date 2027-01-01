#include "Features/DrawcallLimitFix/Features/TreeWind/TreeAnimation.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <string>

namespace DCLF::Features::TreeWind
{
	namespace
	{
		std::string TreeAnimationLine()
		{
			const auto s = TreeAnimation::Take();
			if (!s.installed)
				return fmt::format("[DCLF] tree animation list: off (not installed without the update entry): {} on the list (the manager's last update {:.3f} ms)", s.listed, s.updateMs);
			return fmt::format(
				"[DCLF] tree animation list: {} on the list, {} owned trees off it (the manager's last update {:.3f} ms); {} syncs: {} taken off, {} put back; engine: {} adds ({} taken off again), {} removes of trees off the list, {} clears; "
				"tree list: {} owned BSTreeNodes, {} loops given DCLF's verdicts: {} in / {} out (replacing the engine's {} stale / {} in / {} out), {} without a multibound",
				s.listed, s.held, s.updateMs, s.syncs, s.takenOff, s.putBack, s.engineAdds, s.takenOffAgain, s.engineRemoves, s.clears, s.ownedTrees, s.treeLoops, s.treesIn, s.treesOut, s.replaced[0], s.replaced[1], s.replaced[2],
				s.noMultiBound);
		}

		void Lines(std::string& a_text)
		{
			a_text += TreeAnimationLine() + '\n' + LodWindLine() + '\n';
		}
	}

	void RegisterReport(Api::InstallContext& a_context)
	{
		a_context.RegisterReportLines({ .name = "tree-wind", .always = true, .text = &Lines });
	}
}
