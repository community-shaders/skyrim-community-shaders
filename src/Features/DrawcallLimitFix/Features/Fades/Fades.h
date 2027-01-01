#pragma once

// Steps the fades of the nodes that drawn geometry sits under, as their OnVisible does, and writes the results back onto the nodes.
// Must stay last in FeatureList.cpp, so shared registrations keep their order.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

namespace DCLF::Features::Fades
{
	Api::Feature Feature();
}
