#include "RenderGraph/Native/DeviceLoss.h"

#include <rhi.h>

#include <atomic>

namespace RenderGraph::Engine::Native::DeviceLoss
{
	namespace
	{
		std::atomic<bool> seen{ false };
	}

	void Install()
	{
		rhi::SetDeviceLossCallback([](const rhi::DeviceLossInfo&) { Note(); });
	}

	void Note() { seen.store(true, std::memory_order_release); }

	bool Seen() { return seen.load(std::memory_order_acquire); }
}
