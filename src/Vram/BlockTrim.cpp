#include "Vram/BlockTrim.h"

#include "RenderGraph/Engine/Native/FreeSlice.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Vram/Target.h"

#include <ORGModuleServices/Memory/BlockTrim.h>

namespace Vram::BlockTrim
{
	namespace
	{
		org::services::memory::BlockTrim& Trim()
		{
			static org::services::memory::BlockTrim trim(Vram::Target(), { .onBudget = [](std::uint64_t a_budgetBytes, bool a_drainPending) {
				RenderGraph::Engine::Native::FreeSlice::NoteBudget(a_budgetBytes);
				if (a_drainPending)
					RenderGraph::Engine::Native::FreeSlice::RequestDrain();
			} });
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

	void SetTestBudgetLimit(std::uint64_t a_mib)
	{
		Trim().SetTestBudgetLimit(a_mib, RenderGraphRuntime::Get().IsActive());
	}

	void LogCensus(const char* a_why)
	{
		if (RenderGraphRuntime::Get().IsActive())
			org::services::memory::BlockTrim::LogCensus(a_why);
	}
}
