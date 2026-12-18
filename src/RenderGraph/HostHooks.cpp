// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/HostHooks.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"

namespace RenderGraph
{
	org::services::host::HostHooks MakeHostHooks()
	{
		using org::services::host::LogLevel;
		org::services::host::HostHooks hooks;
		hooks.host = []() -> org::GraphHost* {
			auto& runtime = RenderGraphRuntime::Get();
			return runtime.IsActive() ? runtime.Host() : nullptr;
		};
		// Not GraphHost::IsOwnerThread: render ownership and the host's owner thread move to a new thread at different points.
		hooks.isRenderOwner = [] { return FrameAnchors::IsRenderOwner(); };
		hooks.fatal = [](std::string_view a_area, const std::string& a_message) { RenderGraph::Fatal(a_area, a_message); };
		hooks.log = [](LogLevel a_level, std::string_view a_line) {
			switch (a_level) {
			case LogLevel::Info:
				logger::info("[ORG] {}", a_line);
				break;
			case LogLevel::Warning:
				logger::warn("[ORG] {}", a_line);
				break;
			case LogLevel::Error:
				logger::error("[ORG] {}", a_line);
				break;
			case LogLevel::Critical:
				logger::critical("[ORG] {}", a_line);
				break;
			}
		};
		hooks.frameNumber = [] { return Frame::Driver::Current().frame; };
		return hooks;
	}
}
