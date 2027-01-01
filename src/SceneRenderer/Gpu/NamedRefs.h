#pragma once

#include "RenderGraph/BufferRefs.h"

#include <ORGModuleServices/GrowableBufferTypes.h>
#include <Resources/Buffers/VersionedBuffer.h>

namespace SceneRenderer
{
	/** @brief Any thread. Null without a buffer or graph host. Every pass that reads one must declare the named buffer. */
	inline RenderGraph::BufferRef RefOf(const org::services::NamedEntry& a_entry, std::source_location a_where = std::source_location::current())
	{
		return a_entry.version && a_entry.version->buffer ? RenderGraph::DeclaredRefOf(*a_entry.version->buffer, 0, a_where) : RenderGraph::BufferRef{};
	}
}
