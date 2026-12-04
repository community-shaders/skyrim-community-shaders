#include "RenderGraph/Fatal.h"

#include "RenderGraph/RenderGraphRuntime.h"
#include "Testing/Testing.h"

#include <Render/LatchBlock.h>

namespace RenderGraph
{
	void Fatal(std::string_view a_area, std::string_view a_why)
	{
		logger::critical("[ORG] fatal: {}: {}", a_area, a_why);
		spdlog::default_logger()->flush();
		// A test run ends here with the outcome failed. The message box would hold the game until the hang watchdog.
		Testing::ReportFatal(fmt::format("{}: {}", a_area, a_why));
		stl::report_and_fail(fmt::format("Community Shaders: {}: {}", a_area, a_why));
	}

	std::function<void(std::string_view)> FatalHandler(std::string_view a_area)
	{
		return [area = std::string(a_area)](std::string_view a_why) { Fatal(area, a_why); };
	}

	org::GraphHost& RequireGraphHost(std::string_view a_area)
	{
		auto& runtime = RenderGraphRuntime::Get();
		auto* host = runtime.Host();
		if (!host || !runtime.IsActive())
			Fatal(a_area, "the render graph is not running at its setup");
		return *host;
	}

	std::shared_ptr<org::LatchBlock> MakeLatch(std::string a_name, std::uint32_t a_bytes)
	{
		try {
			return org::LatchBlock::Create(std::move(a_name), a_bytes);
		} catch (const std::exception& e) {
			Fatal("latch block", e.what());
		}
	}
}
