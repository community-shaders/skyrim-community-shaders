#pragma once

#include "Feature.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * @brief Graphics API: which API Community Shaders runs the game on. The choice takes effect at the next start.
 *
 * - DXVK Vulkan: DXVK translates the game's D3D11 to Vulkan, and the render graph shares DXVK's device.
 * - Native Vulkan: no DXVK. The render graph makes its own Vulkan device and owns Present (CS_ORG_NATIVE=1). The default.
 * - Native D3D12: as native Vulkan, on BasicRHI's D3D12 device (CS_ORG_NATIVE=1, CS_ORG_NATIVE_BACKEND=d3d12).
 * - System D3D11: the system's D3D11 runtime, with no DXVK and no render graph (CS_NATIVE_D3D11=1). Legacy.
 *
 * Where the mode comes from, first match wins:
 * 1. The switches: CS_ORG_NATIVE (and CS_ORG_NATIVE_BACKEND) or CS_NATIVE_D3D11 set by the user (environment, CommunityShaders.env or the switches file).
 * 2. A test run (CommunityShaders-Test.json): its own switches only (DXVK Vulkan when they set none), so the menu choice never
 *    changes what a test runs.
 * 3. The override in the feature's ini (Data\Shaders\Features\GraphicsAPI.ini, [Override] Mode).
 * 4. The menu choice, saved in SettingsUser.json ("Graphics API": { "Mode": ... }).
 * 5. The default (DefaultMode): native Vulkan.
 *
 * The ini and the settings file take any capitalization of these names (see FromKey):
 * dxvk, guest or legacy-compat (DXVK Vulkan); vulkan or vk; d3d12 or dx12; d3d11 or dx11.
 *
 * The native modes also take "Multithreaded engine" (saved as "Multithreaded", on when missing): on, the render thread, the
 * simulation lane and presentation interpolation; off, lockstep (RenderGraph::Mode::Lockstep), input, update and render in order on
 * the main thread, the compatibility mode. CS_ORG_NATIVE_LOCKSTEP overrides it; a test run without that switch is multithreaded.
 */
struct GraphicsAPI : Feature
{
	enum class Mode : int
	{
		DXVK,
		NativeVulkan,
		NativeD3D12,
		D3D11,
		Count
	};

	/** @brief What decided the mode this session runs on. */
	enum class Source : int
	{
		Default,
		Menu,
		Ini,
		TestRun,
		Environment,
	};

	static GraphicsAPI* GetSingleton();

	/**
	 * @brief SKSEPlugin_Load, after the test configuration and before native mode's switches: picks the mode (see the struct's
	 * comment) and sets CS_ORG_NATIVE and CS_ORG_NATIVE_BACKEND for it. Reads SettingsUser.json itself: State has not loaded yet.
	 */
	static void ApplyAtBoot();

	/** @brief Logs ApplyAtBoot's choice again once SKSE's log is up: SKSE::Init starts the log file over, losing what came before. */
	static void LogBoot();

	/** @brief The mode this session runs on. */
	static Mode BootMode();

	/** @brief Whether this session's native mode is multithreaded (true outside native mode too). */
	static bool BootMultithreaded();

	/** @brief What decided BootMode(). */
	static Source BootSource();

	/** @brief "dxvk", "vulkan", "d3d12" or "d3d11": the spelling the menu saves. */
	static const char* Key(Mode a_mode);

	/**
	 * @brief The mode a key names; Mode::Count when it names none. Ignores ASCII case and surrounding whitespace. Takes Key()'s
	 * spellings and the aliases guest and legacy-compat (DXVK), vk, dx12 and dx11.
	 */
	static Mode FromKey(std::string_view a_key);

	/** @brief Whether this build can run a_mode (native modes need the render graph; D3D12 needs its backend). */
	static bool Available(Mode a_mode);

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

	/** @brief The mode a start with no choice runs: native Vulkan. */
	static Mode DefaultMode();

	// The menu's choices, applied at the next start.
	Mode selected = Mode::NativeVulkan;
	bool multithreaded = true;
};
