// The engine area's observers. Each checks its own switch.

#include "Features/DrawcallLimitFix/Diagnostics/Install.h"

#include "SceneRenderer/Observe/ReleaseGuard.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Diagnostics
{
	void InstallEngine()
	{
		ReleaseGuard::Install();
	}
}
