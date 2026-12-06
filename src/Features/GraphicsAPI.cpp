// Graphics API: the menu's choice between DXVK Vulkan, native Vulkan, native D3D12 and system D3D11, applied at the next start.

#include "Features/GraphicsAPI.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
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
		// ApplyAtBoot sets the mode: DefaultMode cannot run at static initialization (REL is not set up yet).
		GraphicsAPI::Mode mode = GraphicsAPI::Mode::NativeVulkan;
		GraphicsAPI::Source source = GraphicsAPI::Source::Default;
	};

	Boot g_boot;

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

	/** @brief The menu's saved choice, read from SettingsUser.json, or Mode::Count when it holds none. */
	GraphicsAPI::Mode FromSettings()
	{
		const auto settings = Util::FileHelpers::ReadJsonObject(Util::PathHelpers::GetSettingsUserPath(), "user config (Graphics API)");
		if (!settings)
			return GraphicsAPI::Mode::Count;
		const auto feature = settings->find("Graphics API");
		if (feature == settings->end() || !feature->is_object())
			return GraphicsAPI::Mode::Count;
		const auto mode = feature->find("Mode");
		if (mode == feature->end() || !mode->is_string())
			return GraphicsAPI::Mode::Count;
		return GraphicsAPI::FromKey(mode->get<std::string>());
	}

	/**
	 * @brief Writes the menu's choice into SettingsUser.json now, leaving every other entry as it is. The choice only matters at the
	 * next start, so it must not wait for the menu's Save button: without that, a restart found no choice and ran on the default.
	 * Every choice is written, the default's too, so a later change of the default does not move a user who chose a mode.
	 */
	bool SaveChoice(GraphicsAPI::Mode a_mode)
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
		if (!Util::FileHelpers::WriteJsonAtomically(path, settings, 1, "config (Graphics API)"))
			return false;
		logger::info("[Graphics API] Saved {} for the next start in {}", GraphicsAPI::Key(a_mode), path.string());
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
	return REL::Module::IsVR() ? Mode::DXVK : Mode::NativeVulkan;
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

void GraphicsAPI::ApplyAtBoot()
{
	Boot boot{ DefaultMode(), Source::Default };
	if (const auto mode = FromSwitches(); mode != Mode::Count) {
		// Set by the user or a test configuration: left exactly as it is.
		boot = { mode, Source::Environment };
		g_boot = boot;
		logger::info("[Graphics API] {} (set by the switches: CS_ORG_NATIVE={}, CS_ORG_NATIVE_BACKEND={}, CS_NATIVE_D3D11={})", ModeName(mode),
			Switches::Value("CS_ORG_NATIVE"), Switches::Value("CS_ORG_NATIVE_BACKEND"), Switches::Value("CS_NATIVE_D3D11"));
		return;
	}
	if (Testing::Configured()) {
		boot = { Mode::DXVK, Source::TestRun };
	} else if (const auto ini = FromIni(); ini != Mode::Count) {
		boot = { ini, Source::Ini };
	} else if (const auto menu = FromSettings(); menu != Mode::Count) {
		boot = { menu, Source::Menu };
	}
	if (!Available(boot.mode)) {
		logger::error("[Graphics API] {} (set by {}) is not in this build; running on DXVK Vulkan", ModeName(boot.mode), SourceName(boot.source));
		boot.mode = Mode::DXVK;
	}
	g_boot = boot;
	if (boot.mode == Mode::D3D11) {
		Switches::Set("CS_NATIVE_D3D11", "1");
	} else if (boot.mode != Mode::DXVK) {
		Switches::Set("CS_ORG_NATIVE", "1");
		Switches::Set("CS_ORG_NATIVE_BACKEND", boot.mode == Mode::NativeD3D12 ? "d3d12" : "vulkan");
	}
	logger::info("[Graphics API] {} (set by {})", ModeName(boot.mode), SourceName(boot.source));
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
		{ T(TKEY("key_feature_1"), "DXVK Vulkan: the game's Direct3D 11 translated to Vulkan"),
			T(TKEY("key_feature_2"), "Native Vulkan: no DXVK, the render graph owns the device (default)"),
			T(TKEY("key_feature_3"), "Native Direct3D 12: as native Vulkan, on Direct3D 12 (experimental)"),
			T(TKEY("key_feature_4"), "System Direct3D 11: the game's own Direct3D 11, no DXVK and no render graph (legacy)") } };
}

void GraphicsAPI::DrawSettings()
{
	const auto& theme = Menu::GetSingleton()->GetTheme();
	const std::array<const char*, static_cast<size_t>(Mode::Count)> labels = {
		T(TKEY("mode_dxvk"), "DXVK Vulkan"),
		T(TKEY("mode_vulkan"), "Native Vulkan"),
		T(TKEY("mode_d3d12"), "Native Direct3D 12 (experimental)"),
		T(TKEY("mode_d3d11"), "System Direct3D 11 (legacy)"),
	};
	const std::array<const char*, static_cast<size_t>(Mode::Count)> tooltips = {
		T(TKEY("mode_dxvk_tooltip"), "DXVK translates the game's Direct3D 11 to Vulkan. The most complete and tested mode."),
		T(TKEY("mode_vulkan_tooltip"), "No DXVK: Community Shaders makes its own Vulkan device and draws the game through its render graph."),
		T(TKEY("mode_d3d12_tooltip"), "No DXVK: as Native Vulkan, on a Direct3D 12 device. Some features are not available yet."),
		T(TKEY("mode_d3d11_tooltip"), "No DXVK and no render graph: the system's Direct3D 11 runtime, as the game ships. Graph features are off."),
	};

	const auto boot = BootMode();
	const auto source = BootSource();
	ImGui::Text("%s %s", T(TKEY("running_on"), "Running on:"), labels[static_cast<size_t>(boot)]);

	const bool overridden = source == Source::Environment || source == Source::Ini || source == Source::TestRun;
	ImGui::Spacing();
	ImGui::TextUnformatted(T(TKEY("next_start"), "At the next start:"));
	for (int i = 0; i < static_cast<int>(Mode::Count); ++i) {
		const auto mode = static_cast<Mode>(i);
		Util::DisableGuard disable(!Available(mode));
		if (ImGui::RadioButton(labels[i], selected == mode) && selected != mode) {
			selected = mode;
			SaveChoice(mode);
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(tooltips[i]);
			if (!Available(mode))
				ImGui::TextUnformatted(T(TKEY("not_built"), "This build does not include this mode."));
		}
	}

	ImGui::Spacing();
	if (overridden) {
		const char* why = source == Source::Ini ?
		                      T(TKEY("override_ini"), "GraphicsAPI.ini ([Override] Mode) sets the mode, so this choice applies only once that line is removed.") :
		                  source == Source::TestRun ?
		                      T(TKEY("override_test"), "This is a test run: its configuration sets the mode, and this choice applies to normal starts.") :
		                      T(TKEY("override_env"), "The environment (CS_ORG_NATIVE or CS_NATIVE_D3D11) sets the mode, so this choice applies only once that variable is unset.");
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextColored(theme.StatusPalette.Warning, "%s", why);
		ImGui::PopTextWrapPos();
	} else if (selected != boot) {
		ImGui::TextColored(theme.StatusPalette.RestartNeeded, "%s", T(TKEY("restart"), "Restart the game to switch the graphics API."));
	}
}

void GraphicsAPI::LoadSettings(json& o_json)
{
	selected = DefaultMode();
	if (const auto found = o_json.find("Mode"); found != o_json.end() && found->is_string()) {
		const auto mode = FromKey(found->get<std::string>());
		if (mode != Mode::Count)
			selected = mode;
	}
}

void GraphicsAPI::SaveSettings(json& o_json)
{
	o_json["Mode"] = Key(selected);
}

void GraphicsAPI::RestoreDefaultSettings()
{
	selected = DefaultMode();
}
