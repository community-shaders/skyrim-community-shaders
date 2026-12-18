// The scene area's observers, each subscribed only when the run's switches ask. Observers of one event run in subscription order.

#include "Features/DrawcallLimitFix/Diagnostics/Install.h"

#include "SceneObservers.h"
#include "SceneRenderer/Observe/Observation.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Diagnostics
{
	void InstallScene()
	{
#if !defined(CS_NO_DCLF_DIAGNOSTICS)
		// CS_DCLF_PARITY runs the mirror's probe every frame. Otherwise it is the compatibility monitor's, while the player has it on.
		InstallMirrorParity(!Observe().parity);
#endif
	}
}
