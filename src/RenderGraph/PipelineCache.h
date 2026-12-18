#pragma once

// The render graph device's on-disk pipeline cache, so a pipeline built in one run is not compiled again in the next.
// DCLF's Lighting pipelines took about 300 ms each to build on a GTX 1070 Ti without it. The saves are ORGModuleServices'
// PipelineCacheSaver; this names the file and runs the saves on the streaming executor.

#include <memory>
#include <string>

#include <rhi.h>

namespace RenderGraph::PipelineCache
{
	/**
	 * @brief The cache file for a backend, inside the shader store's folder (which a start does not clear). Empty when
	 * CS_ORG_PIPELINE_CACHE=0 turns the cache off.
	 */
	std::string PathFor(rhi::Backend a_backend);

	/** @brief Render thread, once a frame: PipelineCacheSaver::Tick, which saves when pipelines stop coming and logs the cache's state. */
	void Tick(const std::shared_ptr<rhi::DevicePtr>& a_device);

	/** @brief Any thread. The next Tick saves without waiting for pipelines to stop coming (PipelineCacheSaver::RequestSave). */
	void RequestSave();

	/** @brief Any thread. Whether a save runs, or one RequestSave asked for has not started (PipelineCacheSaver::SavePending). */
	bool SavePending();

	/** @brief Before the device goes: waits up to two seconds for a save in progress, which holds the device. */
	void WaitForSave();
}
