#include "SceneRenderer/Gpu/Pipelines/PipelineKeySource.h"

#include "RenderGraph/Backend.h"
#include "RenderGraph/RenderGraphRuntime.h"

namespace SceneRenderer
{
	namespace PipelineManifestDetail
	{
		std::wstring FileName(std::wstring_view a_suffix = {})
		{
			return std::wstring(::RenderGraph::Backend::IsD3D12() ? L"dclf-pipelines-d3d12" : L"dclf-pipelines-vulkan") + std::wstring(a_suffix) + L".txt";
		}

		std::string ManifestVersion()
		{
			return std::format("# key layout {:016X}", PipelineKeyLayout());
		}

		/** @brief With what a build may also fail for: the shader files and the driver that compiled them. */
		std::string UnbuildableVersion()
		{
			std::uint64_t sources = 0;
			if (RenderGraphRuntime::PipelineRegistry())
				for (const auto& path : RenderGraphRuntime::ShaderSourceFiles()) {
					std::error_code ec;
					const auto size = std::filesystem::file_size(path, ec);
					const auto written = std::filesystem::last_write_time(path, ec);
					// A sum, since the files are listed in no fixed order.
					sources += std::hash<std::string>{}(std::format("{}|{}|{}", path.generic_string(), size, written.time_since_epoch().count()));
				}
			const auto device = RenderGraphRuntime::Describe();
			return std::format("{} sources {:016X} driver {:X}:{:X}:{:X}", ManifestVersion(), sources, device.vendorId, device.deviceId, device.driverVersion);
		}
	}

	org::services::KeyList& PipelineManifest()
	{
		static auto& manifest = MakeKeyList(PipelineManifestDetail::FileName(), "pipeline manifest", PipelineManifestDetail::ManifestVersion());
		return manifest;
	}

	org::services::KeyList& UnbuildablePipelines()
	{
		static auto& unbuildable = MakeKeyList(PipelineManifestDetail::FileName(L"-unbuildable"), "unbuildable pipeline list", PipelineManifestDetail::UnbuildableVersion());
		return unbuildable;
	}

	PipelineManifestLines StartupPipelineLines(std::string& a_sources)
	{
		auto lines = PipelineManifest().Keys();
		std::size_t local = 0, added = 0;
		for (const auto& [tag, tagLines] : lines)
			local += tagLines.size();
		const auto shipped = ShippedKeys(PipelineManifestDetail::FileName(), "shipped pipeline manifest", PipelineManifestDetail::ManifestVersion());
		const auto unbuildable = shipped.empty() ? PipelineManifestLines{} : UnbuildablePipelines().Keys();
		for (const auto& [tag, tagLines] : shipped) {
			const auto left = unbuildable.find(tag);
			auto& into = lines[tag];
			for (const auto& identity : tagLines)
				if (into.size() < kMaxKeysPerTag && (left == unbuildable.end() || !left->second.contains(identity)))
					added += into.insert(identity).second ? 1u : 0u;
		}
		a_sources = std::format("{} local, {} shipped", local, added);
		return lines;
	}
}
