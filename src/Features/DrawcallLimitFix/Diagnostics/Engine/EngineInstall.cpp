// The engine area's observers. Each checks its own switch.

#include "Features/DrawcallLimitFix/Diagnostics/Install.h"

#include "Features/DrawcallLimitFix/Core/Observe/ReleaseGuard.h"

namespace DCLF::Diagnostics
{
	void InstallEngine()
	{
		ReleaseGuard::Install();
	}
}
