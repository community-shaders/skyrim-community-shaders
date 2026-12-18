// Registers the billboards feature: the billboard parent.

#include "Features/DrawcallLimitFix/Features/Billboards/Billboards.h"
#include "SceneRenderer/Settings/Switches.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Billboards
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterParent({ .parent = Api::EngineParent::Billboard, .leaves = Api::ParentLeaves::TurnedShapes });
			// 0x140d3e650 runs each child's UpdateDownwardPass before ParticleSnapshots takes its snapshot.
			a_context.RegisterParent({ .parent = Api::EngineParent::Billboard, .leaves = Api::ParentLeaves::ParticleSystems });
		}
	}

	Api::Feature Feature()
	{
		return { "billboards", &Install };
	}
}
