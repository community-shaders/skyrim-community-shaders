#pragma once

// Switch nodes (dclf-architecture.md, "Switch nodes"): DCLF draws the leaves under an NiSwitchNode on frames
// when every switch on their path selects their branch. The feature registers the parent contribution.
// Core keeps the selections themselves, since the entry ownership follows every switch below a root.
// Included by the feature's sources only.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::SwitchNodes
{
	Api::Feature Feature();
}
