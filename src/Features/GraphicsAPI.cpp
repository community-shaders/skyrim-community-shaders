#include "Features/GraphicsAPI.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/D3D12Device.h"
#include "State.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Switches.h"
#include "Utils/UI.h"
#include "Utils/Wine.h"

#include <imgui.h>

#include <optional>

#define I18N_KEY_PREFIX "feature.graphics_api."

namespace
{
	using GraphicsMode = RenderGraph::Mode::Kind;

	enum class Source : int
	{
		Default,
		Menu,
		Ini,
		Environment,
	};

	struct Boot
	{
		GraphicsMode mode = GraphicsMode::NativeVulkan;
		GraphicsMode asked = GraphicsMode::NativeVulkan;  // differs from mode when it cannot run here
		Source source = Source::Default;
		bool multithreaded = true;
		bool threadingSwitched = false;  // CS_ORG_NATIVE_LOCKSTEP was set by the user
	};

	Boot g_boot;
	std::string g_d3d12Fallback;  // why the chosen DirectX 12 runs on Vulkan, or empty
	bool g_d3d12OnLinux = false;  // the chosen DirectX 12 runs on Vulkan because of Linux
	bool g_d3d12Agility = false;  // DirectX 12 runs on the Agility SDK CS ships

	/** @brief The mode CS_ORG_NATIVE_BACKEND asks for, or nothing when unset. */
	std::optional<GraphicsMode> FromSwitches()
	{
		const auto backend = Switches::Value("CS_ORG_NATIVE_BACKEND");
		if (backend.empty())
			return std::nullopt;
		if (Switches::EqualsNoCase("CS_ORG_NATIVE_BACKEND", "d3d12"))
			return GraphicsMode::NativeD3D12;
		if (!Switches::EqualsNoCase("CS_ORG_NATIVE_BACKEND", "vulkan"))
			RenderGraph::Fatal("graphics mode", fmt::format("CS_ORG_NATIVE_BACKEND={} is not a backend (vulkan or d3d12)", backend));
		return GraphicsMode::NativeVulkan;
	}

	std::string_view Trimmed(std::string_view a_key)
	{
		constexpr std::string_view kSpace = " \t\r\n";
		const auto first = a_key.find_first_not_of(kSpace);
		return first == std::string_view::npos ? std::string_view{} : a_key.substr(first, a_key.find_last_not_of(kSpace) - first + 1);
	}

	const char* KeyOf(GraphicsMode a_mode)
	{
		return a_mode == GraphicsMode::NativeD3D12 ? "d3d12" : "vulkan";
	}

	std::optional<GraphicsMode> FromKey(std::string_view a_key)
	{
		a_key = Trimmed(a_key);
		if (Util::IEquals(a_key, "vulkan") || Util::IEquals(a_key, "vk"))
			return GraphicsMode::NativeVulkan;
		if (Util::IEquals(a_key, "d3d12") || Util::IEquals(a_key, "dx12"))
			return GraphicsMode::NativeD3D12;
		return std::nullopt;
	}

	bool Available(GraphicsMode a_mode)
	{
		return a_mode == GraphicsMode::NativeVulkan || RenderGraph::Backend::D3D12Built();
	}

	/** @brief The ini's [Override] Mode, or nothing. */
	std::optional<GraphicsMode> FromIni()
	{
		const auto path = Util::PathHelpers::GetFeatureIniPath("GraphicsAPI");
		CSimpleIniA ini;
		ini.SetUnicode();
		if (ini.LoadFile(path.c_str()) < 0)
			return std::nullopt;
		const char* value = ini.GetValue("Override", "Mode", "");
		if (!value || !*value)
			return std::nullopt;
		const auto mode = FromKey(value);
		if (!mode)
			logger::warn("[Graphics API] {}: [Override] Mode = {} is not a mode (vulkan or d3d12); ignored", path.filename().string(), value);
		return mode;
	}

	struct Saved
	{
		std::optional<GraphicsMode> mode;  // nothing when the file names none
		bool multithreaded = true;         // on when the file holds none
	};

	/** @brief The feature's section of a settings file. */
	Saved ReadSaved(const json& a_feature)
	{
		Saved saved;
		if (const auto mode = a_feature.find("Mode"); mode != a_feature.end() && mode->is_string())
			saved.mode = FromKey(mode->get<std::string>());
		if (const auto on = a_feature.find("Multithreaded"); on != a_feature.end() && on->is_boolean())
			saved.multithreaded = on->get<bool>();
		return saved;
	}

	Saved FromSettings()
	{
		const auto settings = Util::FileHelpers::ReadJsonObject(Util::PathHelpers::GetSettingsUserPath(), "user config (Graphics API)");
		if (!settings)
			return {};
		const auto feature = settings->find("Graphics API");
		if (feature == settings->end() || !feature->is_object())
			return {};
		return ReadSaved(*feature);
	}

	/** @brief Writes the choice into SettingsUser.json now, so a restart right after it can't lose it. The default is written too, so changing it
	 * later does not move a user who chose it. */
	bool SaveChoice(GraphicsMode a_mode, bool a_multithreaded)
	{
		const auto path = Util::PathHelpers::GetSettingsUserPath();
		json settings = json::object();
		std::error_code error;
		if (std::filesystem::exists(path, error)) {
			auto loaded = Util::FileHelpers::ReadJsonObject(path, "user config (Graphics API)");
			if (!loaded) {
				// Rewriting an unreadable file would lose the user's other settings.
				logger::error("[Graphics API] {} could not be read, so the choice of {} was not saved", path.string(), KeyOf(a_mode));
				return false;
			}
			settings = std::move(*loaded);
		}
		auto& feature = settings["Graphics API"];
		if (!feature.is_object())
			feature = json::object();
		feature["Mode"] = KeyOf(a_mode);
		feature["Multithreaded"] = a_multithreaded;
		if (!Util::FileHelpers::WriteJsonAtomically(path, settings, 1, "config (Graphics API)"))
			return false;
		logger::info("[Graphics API] Saved {} ({}) for the next start in {}", KeyOf(a_mode), a_multithreaded ? "multithreaded" : "lockstep",
			path.string());
		return true;
	}

	const char* SourceName(Source a_source)
	{
		static constexpr const char* kNames[] = { "the default", "the menu", "GraphicsAPI.ini", "the switches" };
		static_assert(std::size(kNames) == static_cast<size_t>(Source::Environment) + 1);
		return kNames[static_cast<size_t>(a_source)];
	}

	/** @brief CS_ORG_NATIVE_LOCKSTEP when set, else the saved choice. Lockstep also turns the simulation lane off, unless CS_SIM_LANE is set. */
	void ApplyThreading(Boot& a_boot, const Saved& a_saved)
	{
		a_boot.threadingSwitched = Switches::IsSet("CS_ORG_NATIVE_LOCKSTEP");
		a_boot.multithreaded = a_boot.threadingSwitched ? !Switches::On("CS_ORG_NATIVE_LOCKSTEP") : a_saved.multithreaded;
		if (a_boot.multithreaded)
			return;
		if (!Switches::IsSet("CS_SIM_LANE"))
			Switches::Set("CS_SIM_LANE", "off");
		else
			logger::info("[Graphics API] lockstep with CS_SIM_LANE={} as set", Switches::Value("CS_SIM_LANE"));
	}

	/** @brief Runs a DirectX 12 choice on Vulkan on Linux and where no D3D12 runtime can make the device. With CS_ORG_D3D12_SDK set (a
	 * test's), device creation reports the failure instead. */
	void FallBackFromD3D12(GraphicsMode& a_mode, Source a_source)
	{
		if (a_mode != GraphicsMode::NativeD3D12)
			return;
		std::string reason;
		if (Util::Wine::OnLinux()) {
			g_d3d12OnLinux = true;
			reason = "it is not available on Linux";
		} else if (Switches::IsSet("CS_ORG_D3D12_SDK") || RenderGraph::Engine::ResolveD3D12Runtime(reason, g_d3d12Agility)) {
			return;
		}
		logger::warn("[Graphics API] DirectX 12 (set by {}) cannot run here: {}. Running on native Vulkan", SourceName(a_source), reason);
		g_d3d12Fallback = std::move(reason);
		a_mode = GraphicsMode::NativeVulkan;
	}

	void LogChoice()
	{
		logger::info("[Graphics API] {} (set by {}){}", RenderGraph::Mode::Name(g_boot.mode), SourceName(g_boot.source),
			g_boot.multithreaded ? "" : ", lockstep: input, update and render in order on the main thread");
	}
}

void GraphicsAPI::ApplyAtBoot()
{
	Boot boot;
	const Saved saved = FromSettings();
	if (const auto switched = FromSwitches()) {
		boot.mode = *switched;
		boot.source = Source::Environment;
	} else if (const auto ini = FromIni()) {
		boot.mode = *ini;
		boot.source = Source::Ini;
	} else if (saved.mode) {
		boot.mode = *saved.mode;
		boot.source = Source::Menu;
	}
	boot.asked = boot.mode;
	if (!Available(boot.mode)) {
		if (boot.source == Source::Environment)
			RenderGraph::Fatal("graphics mode", "CS_ORG_NATIVE_BACKEND=d3d12, but this build has no D3D12 backend (built with CS_ORG_D3D12=OFF)");
		logger::error("[Graphics API] {} (set by {}) is not in this build; running on native Vulkan", RenderGraph::Mode::Name(boot.mode), SourceName(boot.source));
		boot.mode = GraphicsMode::NativeVulkan;
	}
	FallBackFromD3D12(boot.mode, boot.source);
	ApplyThreading(boot, saved);
	RenderGraph::Mode::Resolve(boot.mode, !boot.multithreaded);
	g_boot = boot;
	LogChoice();
}

void GraphicsAPI::LogBoot()
{
	LogChoice();
	if (!g_d3d12Fallback.empty())
		logger::warn("[Graphics API] DirectX 12 cannot run here: {}. Running on native Vulkan", g_d3d12Fallback);
	else if (g_d3d12Agility)
		logger::info("[Graphics API] DirectX 12 runs on the Agility SDK Community Shaders ships");
}

std::string GraphicsAPI::GetDisplayName()
{
	return T(TKEY("name"), "Graphics API");
}

std::pair<std::string, std::vector<std::string>> GraphicsAPI::GetFeatureSummary()
{
	return { T(TKEY("description"), "Chooses the graphics API Community Shaders runs the game on. Takes effect after a restart."),
		{ T(TKEY("key_feature_vulkan"), "Vulkan: Community Shaders draws the game on its own Vulkan device (default)"),
			T(TKEY("key_feature_d3d12"), "DirectX 12: the same on a DirectX 12 device"),
			T(TKEY("key_feature_multithreaded"), "Multithreaded engine: rendering on its own thread; off runs everything in the game's own order, for compatibility") } };
}

void GraphicsAPI::DrawSettings()
{
	const auto& theme = Menu::GetSingleton()->GetTheme();
	const char* const tooltips[] = {
		T(TKEY("mode_vulkan_tooltip"), "Community Shaders makes its own Vulkan device and draws the game through its render graph. The default."),
		T(TKEY("mode_d3d12_tooltip"), "Community Shaders makes its own DirectX 12 device and draws the game on it as it does with Vulkan."),
	};

	const auto boot = g_boot.mode;
	const auto source = g_boot.source;
	if (!g_boot.multithreaded)
		ImGui::Text("%s %s, %s", T(TKEY("running_on"), "Running on:"), RenderGraph::Mode::Label(boot), T(TKEY("running_lockstep"), "lockstep"));
	else
		ImGui::Text("%s %s", T(TKEY("running_on"), "Running on:"), RenderGraph::Mode::Label(boot));

	const auto warn = [&](const char* a_text) {
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextColored(theme.StatusPalette.Warning, "%s", a_text);
		ImGui::PopTextWrapPos();
	};
	const bool overridden = source == Source::Environment || source == Source::Ini;
	if (g_d3d12OnLinux) {
		warn(T(TKEY("d3d12_linux_fallback"), "DirectX 12 was chosen, but it is not available on Linux, so the game runs on Vulkan."));
	} else if (!g_d3d12Fallback.empty()) {
		warn(I18n::GetSingleton()->Format(TKEY("d3d12_fallback"), { { "reason", g_d3d12Fallback } },
									 "DirectX 12 was chosen, but it cannot run on this system ({reason}), so the game runs on Vulkan. DirectX 12 needs Windows 11, "
									 "or Windows 10 22H2 with its updates from September 2023 or later.")
				.c_str());
	} else if (g_d3d12Agility && boot == GraphicsMode::NativeD3D12) {
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextUnformatted(T(TKEY("d3d12_agility"),
			"This version of Windows has an older DirectX 12, so the game runs on the DirectX 12 Agility SDK that Community Shaders "
			"includes."));
		ImGui::PopTextWrapPos();
	}
	ImGui::Spacing();
	ImGui::TextUnformatted(T(TKEY("next_start"), "At the next start:"));
	for (const auto mode : { GraphicsMode::NativeVulkan, GraphicsMode::NativeD3D12 }) {
		const bool notOnLinux = mode == GraphicsMode::NativeD3D12 && Util::Wine::OnLinux();
		Util::DisableGuard disable(!Available(mode) || notOnLinux);
		if (ImGui::RadioButton(RenderGraph::Mode::Label(mode), selected == mode) && selected != mode) {
			selected = mode;
			SaveChoice(selected, multithreaded);
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(tooltips[static_cast<size_t>(mode)]);
			if (notOnLinux)
				ImGui::TextUnformatted(T(TKEY("not_on_linux"), "Not available on Linux: DirectX 12 would be translated to Vulkan there. Use Vulkan."));
			else if (!Available(mode))
				ImGui::TextUnformatted(T(TKEY("not_built"), "This build does not include this mode."));
		}
	}
	if (ImGui::Checkbox(T(TKEY("multithreaded"), "Multithreaded engine"), &multithreaded))
		SaveChoice(selected, multithreaded);
	Util::SettingHint(T(TKEY("multithreaded_tooltip"),
		"On: Community Shaders renders on its own thread while the game updates, and non-player characters can step at their own rate. "
		"Off: input, the game's update and rendering run one after the other on the game's main thread, as the game does without "
		"Community Shaders. Turn it off when another mod misbehaves."));

	ImGui::Spacing();
	if (overridden) {
		const char* why = source == Source::Ini ?
		                      T(TKEY("override_ini"), "GraphicsAPI.ini ([Override] Mode) sets the mode, so this choice applies only once that line is removed.") :
		                      T(TKEY("override_env"), "The switch CS_ORG_NATIVE_BACKEND sets the mode, so this choice applies only once that switch is unset.");
		warn(why);
	} else if (selected != boot && selected != g_boot.asked) {
		// A choice that could not run at this start will not at the next.
		ImGui::TextColored(theme.StatusPalette.RestartNeeded, "%s", T(TKEY("restart"), "Restart the game to switch the graphics API."));
	}
	if (g_boot.threadingSwitched) {
		warn(T(TKEY("threading_override_env"), "The switch CS_ORG_NATIVE_LOCKSTEP sets the threading, so \"Multithreaded engine\" applies only once that switch is unset."));
	} else if (multithreaded != g_boot.multithreaded) {
		ImGui::TextColored(theme.StatusPalette.RestartNeeded, "%s", T(TKEY("threading_restart"), "Restart the game to switch the multithreaded engine."));
	}
}

void GraphicsAPI::LoadSettings(json& o_json)
{
	const Saved saved = ReadSaved(o_json);
	selected = saved.mode.value_or(GraphicsMode::NativeVulkan);
	multithreaded = saved.multithreaded;
}

void GraphicsAPI::SaveSettings(json& o_json)
{
	o_json["Mode"] = KeyOf(selected);
	o_json["Multithreaded"] = multithreaded;
}

void GraphicsAPI::RestoreDefaultSettings()
{
	selected = GraphicsMode::NativeVulkan;
	multithreaded = true;
}
