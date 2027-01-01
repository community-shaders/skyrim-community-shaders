#pragma once

#include "Feature.h"
#include "State.h"

#include <string>

namespace DCLF::Integrations
{
	// Whether the CS feature an integration supports is loaded and switched on, for its status line. Render thread, which is the one that changes both.
	inline std::string FeatureStatus(::Feature& a_feature)
	{
		if (!a_feature.loaded)
			return "not loaded";
		return globals::state->IsFeatureDisabled(a_feature.GetShortName()) ? "loaded, disabled in the menu" : "loaded";
	}
}
