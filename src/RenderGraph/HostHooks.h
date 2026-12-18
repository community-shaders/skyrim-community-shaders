#pragma once

#include <ORGModuleServices/Host/HostHooks.h>

namespace RenderGraph
{
	/**
	* @brief What CS gives OMS's host services (ORGModuleServices/Host): the runtime's host while it is active, FrameAnchors'
	* render owner, RenderGraph::Fatal, the plugin log with the "[ORG] " prefix, and the frame driver's frame. Every hook reads its
	* source when called, so an object made from these at static init captures nothing.
	*/
	org::services::host::HostHooks MakeHostHooks();
}
