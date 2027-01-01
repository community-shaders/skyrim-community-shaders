#pragma once

// CS's defines for OMS's program builds, given with RenderGraph::Programs::InstallEnvironment.

#if defined(ORG_MODULE_SERVICES_HAS_DXC)

#	include <ORGModuleServices/Programs/ProgramBuild.h>

namespace RenderGraph::ProgramBuild
{
	using Defines = org::services::ProgramDefines;

	/** @brief Marks a_own to take the common defines (State::GetCommonDefines) and the stage's at each build, because they can change while
	*  the program lives. Any thread. */
	Defines WithCommonDefines(const Defines& a_own, const wchar_t* a_target);

	/** @brief A marked list with the common defines as they are now. One without the mark is unchanged. Any thread. */
	Defines RefreshDefines(const Defines& a_defines);
}

#endif
