#include "ShaderCache.h"

#include "Feature.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/PipelineCache.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "ShaderTools/StartupStages.h"
#include "State.h"
#include "Util.h"
#include "Utils/SharedShaderStore.h"

#include <ORGModuleServices/ShaderStore.h>

#include <efsw/efsw.hpp>

#include <chrono>
#include <filesystem>
#include <utility>

namespace SIE
{
	namespace
	{
		/** @brief Reloads what is built from a shader file that changed. */
		class ShaderFileListener : public efsw::FileWatchListener
		{
		public:
			void handleFileAction(efsw::WatchID, const std::string& a_folder, const std::string& a_file, efsw::Action a_action, std::string) override
			{
				if (a_action == efsw::Actions::Delete)
					return;
				// A path that the file system or a narrow conversion rejects must not end the watcher's thread.
				try {
					const auto path = std::filesystem::path(a_folder) / a_file;
					const auto extension = Util::ToLower(path.extension().string());
					if (extension != ".hlsl" && extension != ".hlsli" && extension != ".h")
						return;
					// An editor reports a file while it still writes it.
					(void)RenderGraph::Frame::DetachAfter(std::chrono::milliseconds(100), RenderGraph::Frame::Executor::Streaming, "CS shader file change",
						[file = path.generic_string()] { RenderGraphRuntime::RequestShaderReload(file); });
				} catch (const std::exception& e) {
					logger::warn("The shader file watcher skipped a change in {}: {}", a_folder, e.what());
				}
			}
		};
	}

	struct ShaderCache::FileWatcher
	{
		FileWatcher()
		{
			(void)watcher.addWatch("Data\\Shaders", &listener, true);
			watcher.watch();
		}

		ShaderFileListener listener;
		efsw::FileWatcher watcher;  // ends its thread before the listener goes
	};

	ShaderCache::ShaderCache() = default;
	ShaderCache::~ShaderCache() = default;

	bool ShaderCache::IsCompiling() const
	{
		return StartupStages::GetProgress().busy;
	}

	void ShaderCache::StopCompilation()
	{
		StartupStages::Stop();
	}

	uint64_t ShaderCache::GetCompletedTasks() const
	{
		return StartupStages::GetProgress().done;
	}

	uint64_t ShaderCache::GetTotalTasks() const
	{
		return StartupStages::GetProgress().total;
	}

	std::string ShaderCache::GetCompileTime() const
	{
		return Util::FormatDuration(StartupStages::GetProgress().milliseconds);
	}

	void ShaderCache::DeleteDiskCache()
	{
		// The store has its index in memory too, and would save it back.
		Util::SharedShaderStore()->Clear();
		logger::info("Deleted disk cache");
	}

	void ShaderCache::DeletePipelineCaches()
	{
		RenderGraph::PipelineCache::Clear();
	}

	ShaderCache::ShaderStoreUsage ShaderCache::GetShaderStoreUsage()
	{
		const auto usage = Util::SharedShaderStore()->MeasureArtifacts();
		const auto pipelines = RenderGraph::PipelineCache::MeasureDisk();
		std::error_code ec;
		const std::filesystem::path relative = Util::ShaderStoreFolder();
		const auto absolute = std::filesystem::absolute(relative, ec);
		return { Util::WStringToString((ec ? relative : absolute).wstring()), usage.count, usage.bytes,
			static_cast<uint64_t>(globals::state->shaderStoreMaxMB.load(std::memory_order_relaxed)) << 20, pipelines.files, pipelines.bytes };
	}

	void ShaderCache::SetFileWatcher(bool a_value)
	{
		if (a_value == UseFileWatcher())
			return;
		logger::info("{} the shader file watcher", a_value ? "Starting" : "Stopping");
		fileWatcher = a_value ? std::make_unique<FileWatcher>() : nullptr;
	}

	void ShaderCache::Clear()
	{
		RenderGraphRuntime::RequestShaderReload();
		for (auto* feature : Feature::GetFeatureList()) {
			if (feature->loaded)
				feature->ClearShaderCache();
		}
	}

	void ShaderCache::Reload(const std::function<void()>& a_activate)
	{
		if (pendingReload)
			return;
		pendingReload = a_activate;
		FinishReload();
	}

	void ShaderCache::ServiceFrameEnd()
	{
		if (clearRequested.exchange(false, std::memory_order_acq_rel))
			Clear();
		if (pendingReload)
			FinishReload();
	}

	void ShaderCache::FinishReload()
	{
		// A running request reads what the reload changes.
		if (!StartupStages::Close())
			return;
		std::exchange(pendingReload, {})();
		// Before the clear, whose rebuilds compile with them.
		globals::state->PublishCommonDefines();
		Clear();
		StartupStages::Open();
	}
}
