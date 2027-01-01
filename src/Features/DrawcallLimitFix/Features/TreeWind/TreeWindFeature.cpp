#include "Features/DrawcallLimitFix/Features/TreeWind/TreeList.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWalk.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::TreeWind
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			RegisterObjects(a_context);
			RegisterTables(a_context);
			RegisterSeeds(a_context);
			RegisterScene(a_context);
			RegisterPass(a_context);
			RegisterAnimation(a_context);
			RegisterLodWind(a_context);
			RegisterReport(a_context);
		}

		void Preflight()
		{
			TreeList::Preflight();
			TreeWalk::Preflight();
		}
	}

	Api::Feature Feature()
	{
		return { .name = "tree-wind", .install = &Install, .preflight = &Preflight };
	}
}
