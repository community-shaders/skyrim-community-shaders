#pragma once

#include <ORGModuleServices/Host/ExternalWork.h>
#include <rhi.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

/**
 * @brief The one way to submit GPU work outside the graphs, through ORG's ExternalClient. Each submission lists the graph resources it
 * uses, and its barriers come from the graphs' own ledgers. It always starts with a full memory barrier, for work on untracked
 * resources that the ledgers do not see.
 */
namespace RenderGraph::ExternalWork
{
	using Access = org::services::host::ExternalWork::Access;

	/** @brief Makes the client, once, with the device. A failure is fatal. */
	void Start(std::shared_ptr<org::Runtime> a_runtime, rhi::Device a_device);

	/**
	 * @brief Any thread. Submits now on the graphics queue, after a_waits. a_accesses lists every graph resource the work uses. Fatal when
	 * the client cannot submit. False only after Shutdown.
	 */
	bool Submit(std::string_view a_label, std::span<const Access> a_accesses, const std::function<void(rhi::CommandList&)>& a_record,
		std::shared_ptr<const void> a_keepAlive = {}, std::span<const rhi::TimelinePoint> a_signals = {}, std::span<const rhi::TimelinePoint> a_waits = {});

	/** @brief Submit without waiting for the submission thread: the submission follows the epochs queued so far. a_record still runs now. */
	bool SubmitInOrder(std::string_view a_label, std::span<const Access> a_accesses, const std::function<void(rhi::CommandList&)>& a_record,
		std::shared_ptr<const void> a_keepAlive = {}, std::span<const rhi::TimelinePoint> a_signals = {}, std::span<const rhi::TimelinePoint> a_waits = {});

	/** @brief Any thread. */
	bool Available();

	/** @brief Waits for the client's submissions and drops it, before the host goes. */
	void Shutdown();
}
