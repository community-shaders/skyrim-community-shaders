#pragma once

// The render graph device's on-disk pipeline cache: names the file for ORGModuleServices' PipelineCacheSaver and runs its saves.

#include <cstdint>
#include <memory>
#include <string>

#include <rhi.h>

namespace RenderGraph::PipelineCache
{
	/** @brief The cache file, in the shader store's folder. Empty when CS_ORG_PIPELINE_CACHE=0 turns the cache off. */
	std::string PathFor(rhi::Backend a_backend);

	/** @brief Once a frame: saves when pipelines stop coming, and starts a Clear asked for. Render thread. */
	void Tick(const std::shared_ptr<rhi::DevicePtr>& a_device);

	/** @brief The next Tick saves without waiting for pipelines to stop coming. Any thread. */
	void RequestSave();

	/** @brief Any thread. */
	bool SavePending();

	/** @brief Deletes both backends' files for every device configuration and empties the open cache, on the streaming executor. Files
	*  another running game uses stay. Any thread. */
	void Clear();

	struct DiskUsage
	{
		std::uint32_t files = 0;
		std::uint64_t bytes = 0;
	};
	/** @brief Over both backends and every device configuration. Reads the folder, so call it away from the frame. */
	DiskUsage MeasureDisk();
}
