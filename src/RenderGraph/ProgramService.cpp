// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/ProgramService.h"
#include "RenderGraph/ShaderDebugInfo.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <ORGModuleServices/PipelineRegistry.h>
#include <ORGModuleServices/Programs/ProgramBuild.h>
#include <OpenRenderGraph/Host/HostAccess.h>

#include <atomic>
#include <string>
#include <string_view>

#if defined(ORG_MODULE_SERVICES_HAS_DXC)
#	include "RenderGraph/ProgramBuild.h"
#	include <ORGModuleServices/PipelinePins.h>
#endif

namespace RenderGraph::Programs
{
	void InstallEnvironment()
	{
		org::services::ProgramEnvironment environment;
		environment.shaderRoot = RenderGraphRuntime::kShaderDirectory;
		environment.backend = [] { return Backend::Active(); };
		environment.compiler = [] { return RenderGraphRuntime::Get().ShaderCompiler(); };
		environment.registry = [] { return RenderGraphRuntime::PipelineRegistry(); };
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
		environment.commonDefines = [](const org::services::ProgramDefines& a_own, std::wstring_view a_target) {
			const std::wstring target(a_target);
			return ProgramBuild::WithCommonDefines(a_own, target.c_str());
		};
		environment.refreshDefines = [](const org::services::ProgramDefines& a_defines) { return ProgramBuild::RefreshDefines(a_defines); };
		environment.versionFor = [](const org::services::LivePipelineSlot& a_slot, const org::RecordingContext& a_recording) {
			return org::services::VersionFor(a_slot, a_recording);
		};
#endif
		environment.requestDefines = [] {
			org::services::ProgramDefines defines{ { L"CS_ORG_BINDLESS", L"1" } };
			// For AMD compiler workarounds, such as PortalPrograms.hlsli's interpreter.
			if (RenderGraphRuntime::VendorId() == 0x1002)
				defines.emplace_back(L"CS_GPU_AMD", L"1");
			return defines;
		};
		environment.debugInfo = [] { return ::RenderGraph::ShaderDebugInfo(); };
		// Where BasicRHI binds push tables as uniform buffers (Pascal: descriptor sets with push descriptors).
		environment.spirvBoundPushTables = [] {
			const auto* host = RenderGraphRuntime::Get().Host();
			return host && rhi::vulkan::BoundUniformBuffers(org::host::Device(*host));
		};
		environment.labelPipelines = [](const char* a_label) { rhi::vulkan::set_pipeline_statistics_label(a_label); };
		environment.log = [](org::services::ProgramLogLevel a_level, std::string_view a_message) { LogAt(a_level, fmt::format("[ORG] {}", a_message)); };
		org::services::SetProgramEnvironment(std::move(environment));
	}

	namespace
	{
		std::atomic<org::services::ProgramService*> s_madeService{ nullptr };
	}

	std::uint32_t PendingBuilds()
	{
		const auto* service = s_madeService.load(std::memory_order_acquire);
		return service ? service->PendingCount() : 0;
	}

	org::services::ProgramService& Service()
	{
		// Never destroyed: Stop stops it before the device goes.
		static auto* s_service = [] {
			auto* made = new org::services::ProgramService({
				.scheduler = &Frame::SharedExecutor(),
				.taskClass = Frame::Executor::Preparation,
				// DCLF's build pump compiles there.
				.compileDomain = Frame::Executor::Preparation.domain,
				.fallback = Frame::Executor::Streaming,
				.laneName = "CS programs",
				.host = [] { return static_cast<const org::GraphHost*>(RenderGraphRuntime::Get().Host()); },
				.available = [] { return Available(); },
				.onError = RenderGraph::FatalHandler("Programs"),
			});
			s_madeService.store(made, std::memory_order_release);
			return made;
		}();
		return *s_service;
	}

	bool Available()
	{
		return RenderGraphRuntime::Get().IsActive() && RenderGraphRuntime::Get().Host();
	}

	void Stop()
	{
		if (auto* service = s_madeService.load(std::memory_order_acquire))
			service->Stop();
	}
}
