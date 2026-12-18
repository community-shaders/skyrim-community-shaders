// The scene diagnostics state, one instance.

#include "SceneState.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Diagnostics
{
	SceneState& SceneDiagnostics()
	{
		static SceneState state;
		return state;
	}
}
