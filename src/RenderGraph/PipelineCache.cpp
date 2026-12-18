// The render graph device's on-disk pipeline cache: its file and its saves.
#include "RenderGraph/PipelineCache.h"

#include "RenderGraph/Async/Lanes.h"
#include "Utils/SharedShaderStore.h"
#include "Utils/Switches.h"

#include <ORGModuleServices/PipelineCacheSaver.h>

#include <filesystem>

namespace RenderGraph::PipelineCache
{
	namespace
	{
		org::services::PipelineCacheSaver& Saver()
		{
			// Never destroyed: a save may still run while the process tears down.
			static auto* saver = new org::services::PipelineCacheSaver([](std::function<void()> a_save) {
				// The driver's serialization and the file write: the blocking lane.
				return Frame::Detach(Frame::Executor::Streaming, "pipeline cache save", std::move(a_save));
			});
			return *saver;
		}
	}

	std::string PathFor(rhi::Backend a_backend)
	{
		if (Switches::Off("CS_ORG_PIPELINE_CACHE"))
			return {};
		const auto folder = std::filesystem::path(L"Data/ShaderCache") / Util::kShaderStoreDirName;
		std::error_code ec;
		std::filesystem::create_directories(folder, ec);
		return (folder / (a_backend == rhi::Backend::D3D12 ? "pipelines-d3d12.bin" : "pipelines-vulkan.bin")).string();
	}

	void Tick(const std::shared_ptr<rhi::DevicePtr>& a_device)
	{
		Saver().Tick(a_device);
	}

	void RequestSave()
	{
		Saver().RequestSave();
	}

	bool SavePending()
	{
		return Saver().SavePending();
	}

	void WaitForSave()
	{
		Saver().WaitForSave();
	}
}
