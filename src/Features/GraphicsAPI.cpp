// Graphics API: the menu's choice between DXVK Vulkan, native Vulkan, native D3D12 and system D3D11, and whether native is
// multithreaded, applied at the next start.

#include "Features/GraphicsAPI.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "RenderGraph/Native/D3D12Device.h"
#include "State.h"
#include "Testing/Testing.h"
#include "Utils/FileSystem.h"
#include "Utils/Switches.h"
#include "Utils/UI.h"

#include <array>
#include <cstdlib>
#include <imgui.h>

#define I18N_KEY_PREFIX "feature.graphics_api."

namespace
{
	struct Boot
	{
		GraphicsAPI::Mode mode = GraphicsAPI::Mode::DXVK;
		GraphicsAPI::Source source = GraphicsAPI::Source::Default;
		bool multithreaded = true;
	};

	Boot g_boot;
	// Why the chosen DirectX 12 runs on Vulkan this session, or empty.
	std::string g_d3d12Fallback;
	// DirectX 12 runs on the Agility SDK CS ships, not the system's runtime.
	bool g_d3d12Agility = false;

	/** @brief The mode the switches ask for, or Mode::Count when neither CS_ORG_NATIVE nor CS_NATIVE_D3D11 is set. */
	GraphicsAPI::Mode FromSwitches()
	{
		const auto native = Switches::Value("CS_ORG_NATIVE");
		if (native.empty())
			return Switches::On("CS_NATIVE_D3D11") ? GraphicsAPI::Mode::D3D11 : GraphicsAPI::Mode::Count;
		if (native != "1")
			return GraphicsAPI::Mode::DXVK;
		return Switches::EqualsNoCase("CS_ORG_NATIVE_BACKEND", "d3d12") ? GraphicsAPI::Mode::NativeD3D12 : GraphicsAPI::Mode::NativeVulkan;
	}

	/** @brief The ini override ([Override] Mode), or Mode::Count when the ini sets none. */
	GraphicsAPI::Mode FromIni()
	{
		const auto path = Util::PathHelpers::GetFeatureIniPath("GraphicsAPI");
		CSimpleIniA ini;
		ini.SetUnicode();
		if (ini.LoadFile(path.c_str()) < 0)
			return GraphicsAPI::Mode::Count;
		const char* value = ini.GetValue("Override", "Mode", "");
		if (!value || !*value)
			return GraphicsAPI::Mode::Count;
		const auto mode = GraphicsAPI::FromKey(value);
		if (mode == GraphicsAPI::Mode::Count)
			logger::error("[Graphics API] {}: [Override] Mode = {} is not a mode (dxvk, vulkan, d3d12 or d3d11); ignored", path.filename().string(), value);
		return mode;
	}

	/** @brief The menu's saved choices, read from SettingsUser.json. */
	struct Saved
	{
		GraphicsAPI::Mode mode = GraphicsAPI::Mode::Count;  // Count when the file holds none
		bool multithreaded = true;                          // on when the file holds none, as before the choice existed
	};

	Saved FromSettings()
	{
		Saved saved;
		const auto settings = Util::FileHelpers::ReadJsonObject(Util::PathHelpers::GetSettingsUserPath(), "user config (Graphics API)");
		if (!settings)
			return saved;
		const auto feature = settings->find("Graphics API");
		if (feature == settings->end() || !feature->is_object())
			return saved;
		if (const auto mode = feature->find("Mode"); mode != feature->end() && mode->is_string())
			saved.mode = GraphicsAPI::FromKey(mode->get<std::string>());
		if (const auto threads = feature->find("Multithreaded"); threads != feature->end() && threads->is_boolean())
			saved.multithreaded = threads->get<bool>();
		return saved;
	}

	bool IsNative(GraphicsAPI::Mode a_mode)
	{
		return a_mode == GraphicsAPI::Mode::NativeVulkan || a_mode == GraphicsAPI::Mode::NativeD3D12;
	}

	/**
	 * @brief Writes the menu's choice into SettingsUser.json now, leaving every other entry as it is. The choice only matters at the
	 * next start, so it must not wait for the menu's Save button: without that, a restart found no choice and ran on the default.
	 * Every choice is written, the default's too, so a later change of the default does not move a user who chose a mode.
	 */
	bool SaveChoice(GraphicsAPI::Mode a_mode, bool a_multithreaded)
	{
		const auto path = Util::PathHelpers::GetSettingsUserPath();
		json settings = json::object();
		std::error_code error;
		if (std::filesystem::exists(path, error)) {
			auto loaded = Util::FileHelpers::ReadJsonObject(path, "user config (Graphics API)");
			if (!loaded) {
				// Rewriting an unreadable file would lose the user's other settings.
				logger::error("[Graphics API] {} could not be read, so the choice of {} was not saved", path.string(), GraphicsAPI::Key(a_mode));
				return false;
			}
			settings = std::move(*loaded);
		}
		auto& feature = settings["Graphics API"];
		if (!feature.is_object())
			feature = json::object();
		feature["Mode"] = GraphicsAPI::Key(a_mode);
		feature["Multithreaded"] = a_multithreaded;
		if (!Util::FileHelpers::WriteJsonAtomically(path, settings, 1, "config (Graphics API)"))
			return false;
		logger::info("[Graphics API] Saved {} ({}) for the next start in {}", GraphicsAPI::Key(a_mode), a_multithreaded ? "multithreaded" : "lockstep",
			path.string());
		return true;
	}

	const char* SourceName(GraphicsAPI::Source a_source)
	{
		switch (a_source) {
		case GraphicsAPI::Source::Menu:
			return "the menu";
		case GraphicsAPI::Source::Ini:
			return "GraphicsAPI.ini";
		case GraphicsAPI::Source::TestRun:
			return "the test run";
		case GraphicsAPI::Source::Environment:
			return "the switches";
		default:
			return "the default";
		}
	}

	const char* ModeName(GraphicsAPI::Mode a_mode)
	{
		switch (a_mode) {
		case GraphicsAPI::Mode::NativeVulkan:
			return "Native Vulkan";
		case GraphicsAPI::Mode::NativeD3D12:
			return "Native D3D12";
		case GraphicsAPI::Mode::D3D11:
			return "System D3D11";
		default:
			return "DXVK Vulkan";
		}
	}
}

GraphicsAPI* GraphicsAPI::GetSingleton()
{
	return &globals::features::graphicsAPI;
}

const char* GraphicsAPI::Key(Mode a_mode)
{
	switch (a_mode) {
	case Mode::NativeVulkan:
		return "vulkan";
	case Mode::NativeD3D12:
		return "d3d12";
	case Mode::D3D11:
		return "d3d11";
	default:
		return "dxvk";
	}
}

GraphicsAPI::Mode GraphicsAPI::FromKey(std::string_view a_key)
{
	struct Alias
	{
		std::string_view key;
		Mode mode;
	};
	// Key() gives the spelling the menu writes. The rest are the other names people use for each mode.
	static constexpr Alias kAliases[] = {
		{ "dxvk", Mode::DXVK },
		{ "guest", Mode::DXVK },
		{ "legacy-compat", Mode::DXVK },
		{ "vulkan", Mode::NativeVulkan },
		{ "vk", Mode::NativeVulkan },
		{ "d3d12", Mode::NativeD3D12 },
		{ "dx12", Mode::NativeD3D12 },
		{ "d3d11", Mode::D3D11 },
		{ "dx11", Mode::D3D11 },
	};
	constexpr std::string_view kSpace = " \t\r\n";
	const auto first = a_key.find_first_not_of(kSpace);
	if (first == std::string_view::npos)
		return Mode::Count;
	a_key = a_key.substr(first, a_key.find_last_not_of(kSpace) - first + 1);
	for (const auto& alias : kAliases) {
		if (a_key.size() == alias.key.size() && _strnicmp(a_key.data(), alias.key.data(), alias.key.size()) == 0)
			return alias.mode;
	}
	return Mode::Count;
}

GraphicsAPI::Mode GraphicsAPI::DefaultMode()
{
	return Mode::NativeVulkan;
}

bool GraphicsAPI::Available(Mode a_mode)
{
	switch (a_mode) {
	case Mode::DXVK:
		return true;
	case Mode::NativeVulkan:
	case Mode::D3D11:
		return true;
	case Mode::NativeD3D12:
#if defined(CS_ORG_HAS_D3D12)
		return true;
#else
		return false;
#endif
	default:
		return false;
	}
}

namespace
{
	/**
	 * @brief Native lockstep for a_boot: CS_ORG_NATIVE_LOCKSTEP when set, multithreaded in a test run without it, else the menu's
	 * choice. In lockstep it sets the switch (RenderGraph::Mode reads it) and turns the simulation lane off unless CS_SIM_LANE is set.
	 */
	void ApplyThreading(Boot& a_boot, const Saved& a_saved)
	{
		if (Switches::IsSet("CS_ORG_NATIVE_LOCKSTEP"))
			a_boot.multithreaded = !Switches::On("CS_ORG_NATIVE_LOCKSTEP");
		else if (Testing::Configured())
			a_boot.multithreaded = true;
		else
			a_boot.multithreaded = a_saved.multithreaded;
		if (!IsNative(a_boot.mode)) {
			a_boot.multithreaded = true;
			return;
		}
		if (a_boot.multithreaded)
			return;
		Switches::Set("CS_ORG_NATIVE_LOCKSTEP", "1");
		// The lane steps the world beside the main thread's updates; lockstep runs the engine's own order.
		if (!Switches::IsSet("CS_SIM_LANE"))
			Switches::Set("CS_SIM_LANE", "off");
		else
			logger::info("[Graphics API] lockstep with CS_SIM_LANE={} as set", Switches::Value("CS_SIM_LANE"));
		logger::info("[Graphics API] multithreaded engine off: input, update and render in order on the main thread");
	}
}

namespace
{
	/**
	 * @brief A DirectX 12 choice runs on Native Vulkan when neither the system's D3D12 runtime nor the Agility SDK CS ships can make
	 * the device it needs (RenderGraph::Engine::ResolveD3D12Runtime). Vulkan draws the same frames, so the game starts instead of
	 * failing. CS_ORG_D3D12_SDK forces a runtime for tests, so with it set the device creation reports the failure instead.
	 * @return True when the mode changed to Native Vulkan.
	 */
	bool FallBackFromD3D12(GraphicsAPI::Mode& a_mode, GraphicsAPI::Source a_source)
	{
		if (a_mode != GraphicsAPI::Mode::NativeD3D12 || Switches::IsSet("CS_ORG_D3D12_SDK"))
			return false;
		std::string reason;
		if (RenderGraph::Engine::ResolveD3D12Runtime(reason, g_d3d12Agility))
			return false;
		logger::warn("[Graphics API] DirectX 12 (set by {}) cannot run here: {}. Running on Native Vulkan", SourceName(a_source), reason);
		g_d3d12Fallback = std::move(reason);
		a_mode = GraphicsAPI::Mode::NativeVulkan;
		return true;
	}
}

void GraphicsAPI::ApplyAtBoot()
{
	Boot boot{ DefaultMode(), Source::Default };
	const Saved saved = Testing::Configured() ? Saved{} : FromSettings();
	if (const auto mode = FromSwitches(); mode != Mode::Count) {
		// Set by the user or a test configuration: left as it is, but for DirectX 12 where it cannot run.
		boot.mode = mode;
		boot.source = Source::Environment;
		if (FallBackFromD3D12(boot.mode, boot.source))
			Switches::Set("CS_ORG_NATIVE_BACKEND", "vulkan");
		ApplyThreading(boot, saved);
		g_boot = boot;
		logger::info("[Graphics API] {} (set by the switches: CS_ORG_NATIVE={}, CS_ORG_NATIVE_BACKEND={}, CS_NATIVE_D3D11={})", ModeName(boot.mode),
			Switches::Value("CS_ORG_NATIVE"), Switches::Value("CS_ORG_NATIVE_BACKEND"), Switches::Value("CS_NATIVE_D3D11"));
		return;
	}
	if (Testing::Configured()) {
		boot.mode = Mode::DXVK;
		boot.source = Source::TestRun;
	} else if (const auto ini = FromIni(); ini != Mode::Count) {
		boot.mode = ini;
		boot.source = Source::Ini;
	} else if (saved.mode != Mode::Count) {
		boot.mode = saved.mode;
		boot.source = Source::Menu;
	}
	if (!Available(boot.mode)) {
		logger::error("[Graphics API] {} (set by {}) is not in this build; running on DXVK Vulkan", ModeName(boot.mode), SourceName(boot.source));
		boot.mode = Mode::DXVK;
	}
	FallBackFromD3D12(boot.mode, boot.source);
	if (boot.mode == Mode::D3D11) {
		Switches::Set("CS_NATIVE_D3D11", "1");
	} else if (boot.mode != Mode::DXVK) {
		Switches::Set("CS_ORG_NATIVE", "1");
		Switches::Set("CS_ORG_NATIVE_BACKEND", boot.mode == Mode::NativeD3D12 ? "d3d12" : "vulkan");
	}
	ApplyThreading(boot, saved);
	g_boot = boot;
	logger::info("[Graphics API] {} (set by {})", ModeName(boot.mode), SourceName(boot.source));
}

void GraphicsAPI::LogBoot()
{
	logger::info("[Graphics API] {} (set by {})", ModeName(g_boot.mode), SourceName(g_boot.source));
	if (!g_d3d12Fallback.empty())
		logger::warn("[Graphics API] DirectX 12 cannot run here: {}. Running on Native Vulkan", g_d3d12Fallback);
	else if (g_d3d12Agility)
		logger::info("[Graphics API] DirectX 12 runs on the Agility SDK Community Shaders ships");
}

bool GraphicsAPI::BootMultithreaded()
{
	return g_boot.multithreaded;
}

GraphicsAPI::Mode GraphicsAPI::BootMode()
{
	return g_boot.mode;
}

GraphicsAPI::Source GraphicsAPI::BootSource()
{
	return g_boot.source;
}

std::string GraphicsAPI::GetDisplayName()
{
	return T(TKEY("name"), "Graphics API");
}

std::pair<std::string, std::vector<std::string>> GraphicsAPI::GetFeatureSummary()
{
	return { T(TKEY("description"), "Chooses the graphics API Community Shaders runs the game on. Takes effect after a restart."),
		{ T(TKEY("key_feature_2"), "Vulkan: Community Shaders draws the game on its own Vulkan device (default)"),
			T(TKEY("key_feature_3"), "DirectX 12: the same on a Direct3D 12 device"),
			T(TKEY("key_feature_5"), "Multithreaded engine: rendering on its own thread; off runs everything in the game's own order, for compatibility"),
			T(TKEY("key_feature_4"), "Direct3D 11: the game's own Direct3D 11, no render graph (for testing)"),
			T(TKEY("key_feature_1"), "DXVK guest: the game's Direct3D 11 translated to Vulkan (legacy)") } };
}

void GraphicsAPI::DrawSettings()
{
	const auto& theme = Menu::GetSingleton()->GetTheme();
	const std::array<const char*, static_cast<size_t>(Mode::Count)> labels = {
		T(TKEY("mode_dxvk"), "DXVK Vulkan"),
		T(TKEY("mode_vulkan"), "Native Vulkan (experimental)"),
		T(TKEY("mode_d3d12"), "Native Direct3D 12 (experimental)"),
		T(TKEY("mode_d3d11"), "System Direct3D 11 (legacy)"),
	};
	const std::array<const char*, static_cast<size_t>(Mode::Count)> tooltips = {
		T(TKEY("mode_dxvk_tooltip"), "DXVK translates the game's Direct3D 11 to Vulkan and Community Shaders draws beside it. Kept for comparison; turn Multithreaded engine off on Vulkan or DirectX 12 for compatibility instead."),
		T(TKEY("mode_vulkan_tooltip"), "Community Shaders makes its own Vulkan device and draws the game through its render graph. The default."),
		T(TKEY("mode_d3d12_tooltip"), "As Vulkan, on a Direct3D 12 device. Some features are not available yet."),
		T(TKEY("mode_d3d11_tooltip"), "No render graph: the system's Direct3D 11 runtime, as the game ships. Graph features are off. For testing."),
	};
	// The order the menu lists them in: the native APIs first.
	static constexpr std::array kOrder{ Mode::NativeVulkan, Mode::NativeD3D12, Mode::D3D11, Mode::DXVK };

	const auto boot = BootMode();
	const auto source = BootSource();
	const bool bootNative = IsNative(boot);
	if (bootNative && !BootMultithreaded())
		ImGui::Text("%s %s, %s", T(TKEY("running_on"), "Running on:"), labels[static_cast<size_t>(boot)], T(TKEY("running_lockstep"), "lockstep"));
	else
		ImGui::Text("%s %s", T(TKEY("running_on"), "Running on:"), labels[static_cast<size_t>(boot)]);

	const bool overridden = source == Source::Environment || source == Source::Ini || source == Source::TestRun;
	if (!g_d3d12Fallback.empty()) {
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextColored(theme.StatusPalette.Warning, "%s",
			I18n::GetSingleton()->Format(TKEY("d3d12_fallback"), { { "reason", g_d3d12Fallback } },
				"DirectX 12 was chosen, but it cannot run on this system ({reason}), so the game runs on Vulkan. DirectX 12 needs Windows 11, "
				"or Windows 10 22H2 with its updates from September 2023 or later.").c_str());
		ImGui::PopTextWrapPos();
	} else if (g_d3d12Agility && boot == Mode::NativeD3D12) {
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextUnformatted(T(TKEY("d3d12_agility"),
			"This version of Windows has an older DirectX 12, so the game runs on the DirectX 12 Agility SDK that Community Shaders "
			"includes."));
		ImGui::PopTextWrapPos();
	}
	ImGui::Spacing();
	ImGui::TextUnformatted(T(TKEY("next_start"), "At the next start:"));
	for (const auto mode : kOrder) {
		const auto i = static_cast<size_t>(mode);
		Util::DisableGuard disable(!Available(mode));
		if (ImGui::RadioButton(labels[i], selected == mode) && selected != mode) {
			selected = mode;
			SaveChoice(selected, multithreaded);
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(tooltips[i]);
			if (!Available(mode))
				ImGui::TextUnformatted(T(TKEY("not_built"), "This build does not include this mode."));
		}
	}
	{
		Util::DisableGuard disable(!IsNative(selected));
		if (ImGui::Checkbox(T(TKEY("multithreaded"), "Multithreaded engine"), &multithreaded))
			SaveChoice(selected, multithreaded);
		Util::SettingHint(T(TKEY("multithreaded_tooltip"),
			"On: Community Shaders renders on its own thread while the game updates, and non-player characters can step at their own rate. "
			"Off: input, the game's update and rendering run one after the other on the game's main thread, as the game does without "
			"Community Shaders. Turn it off when another mod misbehaves. Vulkan and DirectX 12 only."));
	}

	ImGui::Spacing();
	const bool threadingChanged = IsNative(selected) && bootNative && multithreaded != BootMultithreaded();
	if (overridden) {
		const char* why = source == Source::Ini ?
		                      T(TKEY("override_ini"), "GraphicsAPI.ini ([Override] Mode) sets the mode, so this choice applies only once that line is removed.") :
		                  source == Source::TestRun ?
		                      T(TKEY("override_test"), "This is a test run: its configuration sets the mode, and this choice applies to normal starts.") :
		                      T(TKEY("override_env"), "The environment (CS_ORG_NATIVE or CS_NATIVE_D3D11) sets the mode, so this choice applies only once that variable is unset.");
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextColored(theme.StatusPalette.Warning, "%s", why);
		ImGui::PopTextWrapPos();
	} else if (selected != boot || threadingChanged) {
		ImGui::TextColored(theme.StatusPalette.RestartNeeded, "%s", T(TKEY("restart"), "Restart the game to switch the graphics API."));
	}
}

void GraphicsAPI::LoadSettings(json& o_json)
{
	selected = DefaultMode();
	multithreaded = true;
	if (const auto found = o_json.find("Mode"); found != o_json.end() && found->is_string()) {
		const auto mode = FromKey(found->get<std::string>());
		if (mode != Mode::Count)
			selected = mode;
	}
	if (const auto found = o_json.find("Multithreaded"); found != o_json.end() && found->is_boolean())
		multithreaded = found->get<bool>();
}

void GraphicsAPI::SaveSettings(json& o_json)
{
	o_json["Mode"] = Key(selected);
	o_json["Multithreaded"] = multithreaded;
}

void GraphicsAPI::RestoreDefaultSettings()
{
	selected = DefaultMode();
	multithreaded = true;
}
