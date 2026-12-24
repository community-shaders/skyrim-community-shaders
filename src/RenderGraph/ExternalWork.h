#pragma once

#include <OpenRenderGraph/ExternalClient.h>
#include <rhi.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

/**
 * @brief CS's one ORG ExternalClient: native mode's one way to submit GPU work outside the graphs, made with the native device.
 *
 * The native immediate context's operations, DCLF's commands outside its epochs (RenderGraphRuntime::EmitCommands) and the
 * present's copy go through it. Each submission lists the graph resources it uses, and its barriers come from the same ledgers
 * the graphs use, so the next graph starts from the right state. It always starts with a full memory barrier, since work it
 * records on untracked resources moves them itself and the ledgers do not see that.
 * Includers must include <rhi_interop_vulkan.h> first, so volk precedes any Vulkan header.
 */
namespace RenderGraph::ExternalWork
{
	using Access = org::ExternalClient::Access;

	/**
	 * @brief Makes the client on a_runtime, with a_device's graphics, compute and copy queues in the graphs' slot order. Native
	 * mode's device creation, once. Open submissions: native mode has no home states, so the ledgers carry what each leaves.
	 * A failure is fatal.
	 */
	void Start(std::shared_ptr<org::Runtime> a_runtime, rhi::Device a_device);

	/**
	 * @brief Records and submits now on the graphics queue, after a_waits. a_accesses lists every graph resource the work uses.
	 * Any thread. A client that cannot submit is fatal.
	 * @return False only after Shutdown, when nothing is submitted any more.
	 */
	bool Submit(std::string_view a_label, std::span<const Access> a_accesses, const std::function<void(rhi::CommandList&)>& a_record,
		std::shared_ptr<const void> a_keepAlive = {}, std::span<const rhi::TimelinePoint> a_signals = {}, std::span<const rhi::TimelinePoint> a_waits = {});

	/**
	 * @brief As Submit, but the render owner does not wait for its epochs on the submission thread. a_record runs before this returns,
	 * on the calling thread. With a submission thread (RenderGraphRuntime::QueuesSubmissions), the admission and the queue submission
	 * are an entry on that thread, after the epochs queued before it. Otherwise it is Submit. A failure there is fatal.
	 * @return False only after Shutdown.
	 */
	bool SubmitInOrder(std::string_view a_label, std::span<const Access> a_accesses, const std::function<void(rhi::CommandList&)>& a_record,
		std::shared_ptr<const void> a_keepAlive = {}, std::span<const rhi::TimelinePoint> a_signals = {}, std::span<const rhi::TimelinePoint> a_waits = {});

	/** @brief Whether there is a client to submit through. Guest mode never has one: DXVK owns its device. Any thread. */
	bool Available();

	/** @brief Waits for the client's submissions and drops it, before the host goes. */
	void Shutdown();
}

