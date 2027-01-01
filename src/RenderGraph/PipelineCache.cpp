#include "RenderGraph/PipelineCache.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Backend.h"
#include "Utils/SharedShaderStore.h"
#include "Utils/Switches.h"

#include <ORGModuleServices/PipelineCacheSaver.h>

#include <rhi_pipeline_cache_files.h>

#include <array>
#include <atomic>
#include <filesystem>

namespace RenderGraph::PipelineCache
{
	namespace
	{
		org::services::PipelineCacheSaver& Saver()
		{
			// Never destroyed: a save may still run while the process tears down.
			static auto* saver = new org::services::PipelineCacheSaver([](std::function<void()> a_save) {
				return Frame::Detach(Frame::Executor::Streaming, "pipeline cache save", std::move(a_save));
			});
			return *saver;
		}

		constexpr std::array kBackends{ rhi::Backend::Vulkan, rhi::Backend::D3D12 };

		std::string FileFor(rhi::Backend a_backend)
		{
			return (Util::ShaderStoreFolder() / (a_backend == rhi::Backend::D3D12 ? "pipelines-d3d12.bin" : "pipelines-vulkan.bin")).string();
		}

		std::atomic<bool> g_ticking{ false };
		std::atomic<bool> g_clearAsked{ false };

		// Without a graph device, a null a_device, nothing has the files open.
		void PostClear(std::shared_ptr<rhi::DevicePtr> a_device)
		{
			const bool posted = Frame::Detach(Frame::Executor::Streaming, "pipeline cache clear", [device = std::move(a_device)] {
				rhi::PipelineCacheStats stats{};
				const bool open = device && *device && (*device)->GetPipelineCacheStats(stats) == rhi::Result::Ok && stats.load != rhi::PipelineCacheLoadResult::Off;
				// Its files are in use while it is open, and the next save would write the old pipelines again.
				if (open)
					(void)(*device)->OpenPipelineCache(nullptr);
				rhi::PipelineCacheFileRemoval total;
				for (const auto backend : kBackends) {
					const auto result = rhi::RemovePipelineCacheFiles(FileFor(backend).c_str());
					total.removed.files += result.removed.files;
					total.removed.bytes += result.removed.bytes;
					total.left.files += result.left.files;
				}
				if (open)
					(void)(*device)->OpenPipelineCache(FileFor(Backend::Active()).c_str());
				logger::info("[ORG] pipeline cache cleared: {} files ({} MB) deleted, {} in use by another game or not deletable", total.removed.files, total.removed.bytes >> 20,
					total.left.files);
			});
			if (!posted)
				logger::warn("[ORG] the scheduler refused to clear the pipeline cache");
		}
	}

	std::string PathFor(rhi::Backend a_backend)
	{
		if (Switches::Off("CS_ORG_PIPELINE_CACHE"))
			return {};
		std::error_code ec;
		std::filesystem::create_directories(Util::ShaderStoreFolder(), ec);
		return FileFor(a_backend);
	}

	void Tick(const std::shared_ptr<rhi::DevicePtr>& a_device)
	{
		g_ticking.store(true, std::memory_order_relaxed);
		if (g_clearAsked.exchange(false))
			PostClear(a_device);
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

	void Clear()
	{
		if (g_ticking.load(std::memory_order_relaxed))
			g_clearAsked.store(true);  // the next tick has the device, whose files are open
		else
			PostClear(nullptr);
	}

	DiskUsage MeasureDisk()
	{
		DiskUsage usage;
		for (const auto backend : kBackends) {
			const auto count = rhi::MeasurePipelineCacheFiles(FileFor(backend).c_str());
			usage.files += count.files;
			usage.bytes += count.bytes;
		}
		return usage;
	}
}
