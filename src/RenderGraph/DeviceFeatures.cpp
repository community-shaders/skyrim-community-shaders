#include "RenderGraph/DeviceFeatures.h"

#include "I18n/I18n.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Mode.h"
#include "Utils/FileSystem.h"
#include "Utils/Wine.h"

#include <rhi.h>
#include <rhi_feature_info.h>

namespace RenderGraph
{
	namespace
	{
		/** @brief How to switch to the other API: a driver may offer a feature on one and not on the other. */
		std::string Advice()
		{
			const bool toD3D12 = !Mode::NativeD3D12();
			if (toD3D12 && Util::Wine::OnLinux())
				return T("ui.gpu_features.advice_driver", "Update the GPU driver.");
			return I18n::GetSingleton()->Format("ui.gpu_features.advice",
				{ { "fallback", Mode::Label(toD3D12 ? Mode::Kind::NativeD3D12 : Mode::Kind::NativeVulkan) }, { "ini", Util::PathHelpers::ToUtf8(Util::PathHelpers::GetFeatureIniPath("GraphicsAPI")) }, { "key", toD3D12 ? "d3d12" : "vulkan" } },
				"Update the GPU driver. If that does not help, choose the other graphics API, {fallback}, with these lines in {ini}:\n\n[Override]\nMode = {key}");
		}
	}

	void RequireDeviceFeatures(const rhi::Device& a_device)
	{
		// Drawcall Limit Fix's shaders do 64-bit address arithmetic, and its shadow views draw with depth clip off.
		rhi::DeviceRequirements requirements{};
		requirements.int64ShaderOps = true;
		requirements.depthClipDisable = true;
		std::vector<std::string> missing;
		if (a_device.MissingRequiredFeatures(requirements, missing) != rhi::Result::Ok)
			Fatal("GPU features", "BasicRHI could not check the device's features");
		::AdapterFeatureInfo adapter{};
		const std::string gpu = a_device.QueryFeatureInfo(&adapter.header) == rhi::Result::Ok ? adapter.name : "?";
		if (missing.empty()) {
			logger::info("[ORG] Required GPU features: {} has all of them ({})", gpu, Mode::Name(Mode::Current()));
			return;
		}
		std::string list;
		for (const auto& feature : missing)
			list += fmt::format("\n- {}", feature);
		Fatal("GPU features", fmt::format("{} does not offer {} required feature(s)", gpu, missing.size()),
			{ .what = I18n::GetSingleton()->Format("ui.gpu_features.missing", { { "mode", Mode::Label(Mode::Current()) }, { "gpu", gpu }, { "features", list }, { "advice", Advice() } },
				  "{mode} needs GPU features that {gpu} or its driver does not offer:{features}\n\n{advice}") });
	}

	void DeviceCreationFailed(std::string_view a_gpu, std::string_view a_why)
	{
		Fatal("graphics device", fmt::format("no device on {}: {}", a_gpu, a_why),
			{ .what = I18n::GetSingleton()->Format("ui.gpu_features.device_failed",
				  { { "mode", Mode::Label(Mode::Current()) }, { "gpu", std::string(a_gpu) }, { "why", std::string(a_why) }, { "advice", Advice() } },
				  "{mode} could not create its device on {gpu}: {why}\n\n{advice}") });
	}
}
