// Hidden nodes feature registration.

#include "Features/DrawcallLimitFix/Features/HiddenNodes/HiddenNodes.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::HiddenNodes
{
	namespace
	{
		void Install(Api::InstallContext&) {}
	}

	Api::Feature Feature()
	{
		// Early hooks, because the kept scene lists and Features/Lod's gates follow the hidden events.
		return { "hidden-nodes", &Install, &InstallStores };
	}
}
