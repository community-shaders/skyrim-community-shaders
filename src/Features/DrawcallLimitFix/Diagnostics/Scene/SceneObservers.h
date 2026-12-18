#pragma once

// The scene observers registered by SceneInstall.cpp, and what one observer shares with another.

#include "SceneView.h"
#include "Features/DrawcallLimitFix/Core/Observe/Hooks.h"
#include "Features/DrawcallLimitFix/Core/Observe/Observation.h"

#include <utility>

namespace DCLF::Diagnostics
{
	void InstallMirrorParity(bool a_switchable = false);

	/** @brief The mirror parity's lines since the last call, newline-terminated, or empty. */
#if defined(CS_NO_DCLF_DIAGNOSTICS)
	inline std::string TakeMirrorParityLines() { return {}; }
#else
	std::string TakeMirrorParityLines();
#endif
}
