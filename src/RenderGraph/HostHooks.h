#pragma once

#include <ORGModuleServices/Host/HostHooks.h>

namespace RenderGraph
{
	/** @brief What CS gives OMS's host services. Every hook reads its source when called, so an object made from these at static init
	*  captures nothing. */
	org::services::host::HostHooks MakeHostHooks();
}
