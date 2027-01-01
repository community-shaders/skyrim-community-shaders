#include "RenderGraph/ExternalWork.h"

#include "RenderGraph/FrameAnchorsHost.h"
#include "RenderGraph/HostHooks.h"
#include "RenderGraph/RenderGraphRuntime.h"

namespace RenderGraph::ExternalWork
{
	namespace
	{
		org::services::host::ExternalWork& Get()
		{
			static org::services::host::ExternalWork work(MakeHostHooks(), "CS external work");
			return work;
		}
	}

	void Start(std::shared_ptr<org::Runtime> a_runtime, rhi::Device a_device)
	{
		Get().Start(std::move(a_runtime), a_device);
		logger::info(
			"[ORG] external work: ORG's external client is ready with the native device (open submissions: each leaves what it used "
			"in the state it declared, for the ledgers to carry on)");
	}

	bool Submit(std::string_view a_label, std::span<const Access> a_accesses, const std::function<void(rhi::CommandList&)>& a_record,
		std::shared_ptr<const void> a_keepAlive, std::span<const rhi::TimelinePoint> a_signals, std::span<const rhi::TimelinePoint> a_waits)
	{
		// Stages whose commit point this is come first on the GPU.
		::FrameAnchors::BeforeGpuWork("external work");
		// So do the epochs still on the submission thread.
		RenderGraphRuntime::Get().DrainSubmissions("external work");
		return Get().Submit(a_label, a_accesses, a_record, std::move(a_keepAlive), a_signals, a_waits);
	}

	bool SubmitInOrder(std::string_view a_label, std::span<const Access> a_accesses, const std::function<void(rhi::CommandList&)>& a_record,
		std::shared_ptr<const void> a_keepAlive, std::span<const rhi::TimelinePoint> a_signals, std::span<const rhi::TimelinePoint> a_waits)
	{
		auto& runtime = RenderGraphRuntime::Get();
		if (!runtime.QueuesSubmissions())
			return Submit(a_label, a_accesses, a_record, std::move(a_keepAlive), a_signals, a_waits);
		// Stages whose commit point this is commit first. Their epochs are queued ahead of this work.
		::FrameAnchors::BeforeGpuWork("external work");
		return Get().SubmitInOrder(*runtime.Host(), a_label, a_accesses, a_record, std::move(a_keepAlive), a_signals, a_waits);
	}

	bool Available()
	{
		return Get().Available();
	}

	void Shutdown()
	{
		Get().Shutdown();
	}
}
