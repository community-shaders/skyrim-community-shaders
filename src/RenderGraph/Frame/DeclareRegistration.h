#pragma once

#include "RenderGraph/FrameAnchors.h"

#include <source_location>

/** @brief The anchors' registration, private to Declare.cpp. Features register through Frame::DeclareClient, so a registration and the stage
*  builds that hold it switch in at one Begin. */
namespace FrameAnchors
{
	/** @brief Registers or replaces a client. False, logged, on a bad desc or an inactive runtime. Fatal without the shared constants. Render
	*  thread. */
	bool Register(ClientDesc a_client, const std::source_location& a_where = std::source_location::current());
}
