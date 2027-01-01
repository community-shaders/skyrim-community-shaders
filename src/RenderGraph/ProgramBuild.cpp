#if defined(ORG_MODULE_SERVICES_HAS_DXC)

#	include "RenderGraph/ProgramBuild.h"

#	include "RenderGraph/CommonDefines.h"
#	include "State.h"

namespace RenderGraph::ProgramBuild
{
	Defines WithCommonDefines(const Defines& a_own, const wchar_t* a_target)
	{
		return CommonDefines::Mark(a_own, a_target ? a_target : L"");
	}

	Defines RefreshDefines(const Defines& a_defines)
	{
		return CommonDefines::Join(a_defines, *globals::state->GetCommonDefines(), *globals::state->GetImageSpaceDefines());
	}
}

#endif
