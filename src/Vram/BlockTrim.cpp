#include "Vram/BlockTrim.h"

#include "RenderGraph/Native/FreeSlice.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Vram/Target.h"

#include <ORGModuleServices/Memory/BlockTrim.h>

#include <cstdint>

namespace Vram::BlockTrim
{
	namespace
	{
		org::services::memory::BlockTrim& Trim()
		{
			static org::services::memory::BlockTrim trim(Vram::Target(), { .drainPendingFrees = &RenderGraph::Engine::Native::FreeSlice::RequestDrain });
			return trim;
		}
	}

	void AtFrameEnd()
	{
		auto& runtime = RenderGraphRuntime::Get();
		if (!runtime.IsActive() || !runtime.Host())
			return;
		Trim().AtFrameEnd();
	}

	void NotifyFocus(bool a_focused)
	{
		Trim().NotifyFocus(a_focused);
	}
}
