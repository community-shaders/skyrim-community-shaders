// Retirement: CS's retirement clock, moved by the graph host's retired callback.
#include "RenderGraph/Async/Retirement.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <ORGModuleServices/BackingPool.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>

#include <atomic>

namespace RenderGraph::Frame::Retirement
{
	namespace
	{
		std::atomic<void (*)()> g_retiredWake{ nullptr };
	}

	const std::shared_ptr<org::services::RetirementClock>& Clock()
	{
		static const auto clock = std::make_shared<org::services::RetirementClock>();
		return clock;
	}

	std::uint64_t SubmittedPoint()
	{
		const auto* host = RenderGraphRuntime::Get().Host();
		return host ? host->SubmissionsMade() : 0;
	}

	void NoteGraphSubmissionsRetired(std::uint64_t a_submissions)
	{
		Clock()->Advance(a_submissions);
		if (const auto wake = g_retiredWake.load(std::memory_order_acquire))
			wake();
	}

	void SetRetiredWake(void (*a_wake)())
	{
		if (void (*known)() = nullptr; !g_retiredWake.compare_exchange_strong(known, a_wake, std::memory_order_acq_rel) && known != a_wake)
			RenderGraph::Fatal("retirement", "a second listener asked for the graph's retired callback (SetRetiredWake), which has room for one");
	}
}
