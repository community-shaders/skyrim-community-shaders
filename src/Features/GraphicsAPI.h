#pragma once

#include "Feature.h"
#include "RenderGraph/Mode.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * @brief Which API Community Shaders runs the game on, from the next start: Vulkan (the default), or Direct3D 12, which is not
 * available on Linux.
 *
 * The first of these decides:
 * 1. The switch CS_ORG_NATIVE_BACKEND, set by the user.
 * 2. A test run: Vulkan, so that the menu choice never changes what a test runs.
 * 3. The override in GraphicsAPI.ini ([Override] Mode).
 * 4. The menu choice in SettingsUser.json. Both files take vulkan, vk, d3d12 or dx12, and any other name counts as no
 *    choice.
 *
 * "Multithreaded engine" off is the compatibility mode: input, update and render run in order on the main thread
 * (RenderGraph::Mode::Lockstep). CS_ORG_NATIVE_LOCKSTEP overrides it.
 */
struct GraphicsAPI : Feature
{
	/** @brief Chooses the graphics mode (RenderGraph::Mode). In SKSEPlugin_Load, before the renderer reads its switches and before State has loaded, so it reads SettingsUser.json itself. */
	static void ApplyAtBoot();

	/** @brief Logs ApplyAtBoot's choice again, since SKSE::Init starts the log file over. */
	static void LogBoot();

	std::string GetName() override { return "Graphics API"; }
	std::string GetDisplayName() override;
	std::string GetShortName() override { return "GraphicsAPI"; }
	std::string_view GetCategory() const override { return FeatureCategories::kUtility; }
	bool IsCore() const override { return true; }
	bool IsAlwaysEnabled() const override { return true; }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;

	void DrawSettings() override;
	void LoadSettings(json& o_json) override;
	void SaveSettings(json& o_json) override;
	void RestoreDefaultSettings() override;

	// Applied at the next start.
	RenderGraph::Mode::Kind selected = RenderGraph::Mode::Kind::NativeVulkan;
	bool multithreaded = true;
};
