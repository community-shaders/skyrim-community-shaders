#include "RenderGraph/DeviceFeatures.h"

#include "I18n/I18n.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Mode.h"
#include "Utils/FileSystem.h"

#include <rhi.h>
#include <rhi_feature_info.h>

namespace RenderGraph
{
	namespace
	{
		/** @brief The mode as the Graphics API menu names it. */
		std::string ModeLabel()
		{
			switch (Mode::Current()) {
			case Mode::Kind::NativeVulkan:
				return T("feature.graphics_api.mode_vulkan", "Native Vulkan (experimental)");
			case Mode::Kind::NativeD3D12:
				return T("feature.graphics_api.mode_d3d12", "Native Direct3D 12 (experimental)");
			default:
				return T("feature.graphics_api.mode_dxvk", "DXVK Vulkan");
			}
		}

		/**
		 * @brief How to switch modes. A native mode falls back to DXVK, which runs on more GPUs. DXVK falls back to the system's
		 * Direct3D 11, which has no render graph.
		 */
		std::string Advice()
		{
			const bool native = Mode::Native();
			return I18n::GetSingleton()->Format("ui.gpu_features.advice",
				{ { "fallback", native ? T("feature.graphics_api.mode_dxvk", "DXVK Vulkan") : T("feature.graphics_api.mode_d3d11", "System Direct3D 11 (legacy)") },
					{ "ini", Util::PathHelpers::GetFeatureIniPath("GraphicsAPI").string() }, { "key", native ? "dxvk" : "d3d11" } },
				"Update the GPU driver. If that does not help, choose another graphics API, such as {fallback}: in the Community Shaders menu "
				"(Graphics API), or with these lines in {ini}:\n\n[Override]\nMode = {key}");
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
			{ .what = I18n::GetSingleton()->Format("ui.gpu_features.missing", { { "mode", ModeLabel() }, { "gpu", gpu }, { "features", list }, { "advice", Advice() } },
				  "{mode} needs GPU features that {gpu} or its driver does not offer:{features}\n\n{advice}") });
	}

	void DeviceCreationFailed(std::string_view a_gpu, std::string_view a_why)
	{
		Fatal("graphics device", fmt::format("no device on {}: {}", a_gpu, a_why),
			{ .what = I18n::GetSingleton()->Format("ui.gpu_features.device_failed",
				  { { "mode", ModeLabel() }, { "gpu", std::string(a_gpu) }, { "why", std::string(a_why) }, { "advice", Advice() } },
				  "{mode} could not create its device on {gpu}: {why}\n\n{advice}") });
	}
}
