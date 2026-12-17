#include "RuntimeDynamicLOD.h"

#include "LinearLighting.h"
#include "Menu.h"
#include "RuntimeDynamicLOD/LargeReferenceFix.h"
#include "Utils/FileSystem.h"
#include "Utils/UI.h"

#include <ShlObj.h>
#include <fstream>
#include <imgui_stdlib.h>
#include <pystring/pystring.h>

#ifdef RUNTIME_LOD
#	include <cslod/InGame.h>
#	include <cslod/ProgressWindow.h>
#endif

#define I18N_KEY_PREFIX "feature.runtime_dynamic_lod."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RuntimeDynamicLOD::Settings,
	MakeLOD,
	Terrain,
	Objects,
	Trees,
	Grass,
	Occlusion,
	GlowingWindows,
	DynamicLOD,
	FakeLights,
	LargeTrees,
	Worldspaces,
	FixLargeReferences)

namespace
{
	using Settings = RuntimeDynamicLOD::Settings;
	using Util::Settings::RestartFieldInfo;

	// Everything is read once, at the game's start.
#define RESTART_FIELD(a_field, a_label) \
	RestartFieldInfo { #a_field, a_label, offsetof(Settings, a_field), sizeof(Settings::a_field) }
	constexpr std::array kRestartFields{
		RESTART_FIELD(MakeLOD, "Make LOD When the Game Starts"),
		RESTART_FIELD(Terrain, "Terrain"),
		RESTART_FIELD(Objects, "Objects"),
		RESTART_FIELD(Trees, "Trees"),
		RESTART_FIELD(Grass, "Grass"),
		RESTART_FIELD(Occlusion, "Occlusion Data"),
		RESTART_FIELD(GlowingWindows, "Glowing Windows"),
		RESTART_FIELD(DynamicLOD, "Dynamic LOD"),
		RESTART_FIELD(FakeLights, "Fake Lights"),
		RESTART_FIELD(LargeTrees, "Full Trees in the Distance"),
		RESTART_FIELD(FixLargeReferences, "Fix Large References")
	};
#undef RESTART_FIELD

	/** @brief What the LOD was last made from; without it, it's made again. */
	std::filesystem::path StatePath()
	{
		return Util::PathHelpers::GetCommunityShaderPath() / "RuntimeDynamicLOD.state.json";
	}

#ifdef RUNTIME_LOD
	// Parts of a CS-LOD request that replace the settings', such as rules for which objects get LOD.
	constexpr std::string_view kRequestFile = "RuntimeDynamicLOD.request.json";

	// The LOD's plugins, in the order they load.
	std::vector<std::string> lodPlugins;

	// Reads the plugins' names from plugins.txt, for everything in the game that wants them.
	struct ReadPluginsTxt
	{
		static void thunk(RE::BSTArray<RE::BSFixedString>* a_names, bool a_activeOnly)
		{
			func(a_names, a_activeOnly);
			// Moved, not only added: the game writes the file itself, and then has them before plugins installed later.
			for (const auto& plugin : lodPlugins) {
				const RE::BSFixedString name(plugin);
				for (auto it = a_names->begin(); it != a_names->end();)
					it = *it == name ? a_names->erase(it) : it + 1;
				a_names->push_back(name);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	constexpr auto ReadPluginsTxtSE = REL::make_pattern<"40 55 56 57 48 8D AC 24 90 FD FF FF 48 81 EC 70 03 00 00">();
	constexpr auto ReadPluginsTxtAE = REL::make_pattern<"40 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 80 FD FF FF 48 81 EC 80 03 00 00">();

	bool LoadLast(std::vector<std::string> a_plugins)
	{
		const REL::RelocationID reader(13650, 13758);
		if (!(REL::Module::IsAE() ? REL::verify_code(reader.address(), ReadPluginsTxtAE) : REL::verify_code(reader.address(), ReadPluginsTxtSE)))
			return false;
		lodPlugins = std::move(a_plugins);
		stl::detour_thunk<ReadPluginsTxt>(reader);
		return ReadPluginsTxt::func.address() != 0;
	}

	std::vector<std::string> SplitNames(std::string_view a_text)
	{
		std::vector<std::string> names;
		for (const auto part : std::views::split(a_text, ',')) {
			const auto name = pystring::strip(std::string(std::string_view(part)));
			if (!name.empty())
				names.push_back(name);
		}
		return names;
	}

	std::string MakeRequest(const Settings& a_settings)
	{
		json request;
		request["terrain"]["enabled"] = a_settings.Terrain;
		request["objects"]["enabled"] = a_settings.Objects;
		request["objects"]["windows"] = a_settings.GlowingWindows;
		request["objects"]["windowsHigh"] = a_settings.GlowingWindows && a_settings.DynamicLOD;
		request["objects"]["fakeLights"] = a_settings.FakeLights && a_settings.DynamicLOD;
		request["objects"]["treeLargeReferences"] = a_settings.LargeTrees && a_settings.Objects && a_settings.DynamicLOD;
		request["trees"]["enabled"] = a_settings.Trees;
		request["grass"]["enabled"] = a_settings.Grass;
		request["occlusion"]["enabled"] = a_settings.Occlusion;
		// LOD shaders draw every texture as a legacy diffuse: True PBR materials are baked to the one that shows the same
		// colour under the lighting CS draws with now, Linear Lighting's or the gamma pipeline's.
		const auto& linearLighting = globals::features::linearLighting;
		auto& materials = request["materials"];
		materials["model"] = "communityShaders";
		materials["linearLighting"] = linearLighting.IsLinearLightingActive();
		materials["diffuseGamma"] = linearLighting.settings.diffuseGamma;
		materials["diffuseMidReflectance"] = linearLighting.settings.diffuseMidReflectance;
		materials["diffuseWhiteReflectance"] = linearLighting.settings.diffuseWhiteReflectance;
		if (const auto worldspaces = SplitNames(a_settings.Worldspaces); !worldspaces.empty())
			request["worldspaces"] = worldspaces;

		const auto path = Util::PathHelpers::GetCommunityShaderPath() / kRequestFile;
		if (std::ifstream file(path); file) {
			logger::info("[Runtime Dynamic LOD] Using {}", path.string());
			request.merge_patch(json::parse(file));
		}
		return request.dump();
	}

	std::filesystem::path KnownFolder(const KNOWNFOLDERID& a_id)
	{
		wchar_t* text = nullptr;
		const auto result = SHGetKnownFolderPath(a_id, KF_FLAG_DEFAULT, nullptr, &text);
		const std::unique_ptr<wchar_t[], decltype(&CoTaskMemFree)> owned(text, CoTaskMemFree);
		if (FAILED(result))
			throw std::runtime_error("the user's folders weren't found");
		return text;
	}

	cslod::ingame::Paths GetPaths()
	{
		// Documents/My Games/<the game's name>/SKSE, where the name is that of the store's version.
		const auto logs = logger::log_directory();
		if (!logs)
			throw std::runtime_error("the game's folder in Documents wasn't found");
		const auto iniFolder = logs->parent_path();

		std::wstring exe(32768, L'\0');
		exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
		const auto game = std::filesystem::path(exe).parent_path();
		return {
			.data = game / "Data",
			.pluginsTxt = KnownFolder(FOLDERID_LocalAppData) / iniFolder.filename() / "Plugins.txt",
			.iniFolder = iniFolder,
			.state = game / StatePath()
		};
	}

	void LogLine(std::string_view a_level, std::string_view a_message)
	{
		if (a_level == "error")
			logger::error("[Runtime Dynamic LOD] {}", a_message);
		else if (a_level == "warning")
			logger::warn("[Runtime Dynamic LOD] {}", a_message);
		else
			logger::info("[Runtime Dynamic LOD] {}", a_message);
	}

	std::wstring Wide(const char* a_text)
	{
		return stl::utf8_to_utf16(a_text).value_or(L""s);
	}
#endif
}

void RuntimeDynamicLOD::LoadSettings(json& o_json)
{
	settings = o_json;
}

void RuntimeDynamicLOD::SaveSettings(json& o_json)
{
	o_json = settings;
}

void RuntimeDynamicLOD::RestoreDefaultSettings()
{
	settings = {};
}

std::span<const Util::Settings::RestartFieldInfo> RuntimeDynamicLOD::GetRestartRequiredFields() const
{
	return kRestartFields;
}

void RuntimeDynamicLOD::PostPostLoad()
{
	if (REL::Module::IsVR()) {
		logger::warn("[Runtime Dynamic LOD] Skyrim VR isn't supported");
		return;
	}

	if (settings.FixLargeReferences) {
		status.largeReferences = LargeReferenceFix::Install();
		if (*status.largeReferences)
			logger::info("[Runtime Dynamic LOD] Fixed large references");
		else
			logger::warn("[Runtime Dynamic LOD] Large references not fixed: unexpected code (another mod or an unverified runtime)");
	}

	if (settings.MakeLOD)
		MakeLOD();
}

void RuntimeDynamicLOD::MakeLOD()
{
#ifdef RUNTIME_LOD
	if (GetModuleHandleW(L"CS-LOD.dll")) {
		status.outcome = Outcome::OtherLOD;
		status.detail = "CS-LOD.dll";
		logger::warn("[Runtime Dynamic LOD] CS-LOD.dll is installed, so LOD is left to it");
		return;
	}

	try {
		const auto paths = GetPaths();
		const cslod::ingame::Options options{ .settings = MakeRequest(settings), .dynamic = settings.DynamicLOD };
		cslod::ingame::ProgressWindow window(LogLine, { .title = L"Community Shaders",
														  .message = Wide(T(TKEY("window_message"), "Making distant LOD for your load order. Skyrim starts when it's done.")),
														  .skip = Wide(T(TKEY("window_skip"), "Skip this time")),
														  .stopping = Wide(T(TKEY("window_stopping"), "Stopping")) });
		cslod::ingame::Prepared prepared;
		window.Run([&] { prepared = cslod::ingame::Prepare(paths, options, window); });

		status.outcome = !prepared.other.empty() ? Outcome::OtherLOD : prepared.made ? Outcome::Made :
		                                                                               Outcome::UpToDate;
		status.detail = prepared.other;
		status.problem = prepared.problem;
		if (prepared.plugins.empty())
			return;
		if (!LoadLast(prepared.plugins))
			throw std::runtime_error("the game's reading of plugins.txt can't be hooked, so its LOD plugins only load if they're active there");
		status.plugins = prepared.plugins;
		logger::info("[Runtime Dynamic LOD] The game loads {} last", pystring::join(", ", status.plugins));
	} catch (const std::exception& error) {
		// The game starts as it would have without this.
		status.outcome = Outcome::Stopped;
		status.detail = error.what();
		logger::error("[Runtime Dynamic LOD] {}", status.detail);
	}
#else
	status.outcome = Outcome::Stopped;
	status.detail = "built without CS-LOD";
	logger::warn("[Runtime Dynamic LOD] This build has no CS-LOD, so it makes no LOD");
#endif
}

void RuntimeDynamicLOD::DrawStatus()
{
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	if (REL::Module::IsVR()) {
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_vr"), "Skyrim VR isn't supported."));
		return;
	}

	switch (status.outcome) {
	case Outcome::NotRun:
		ImGui::TextColored(palette.Disable, "%s", T(TKEY("status_not_run"), "No LOD was made at this launch."));
		break;
	case Outcome::Made:
		ImGui::TextColored(palette.SuccessColor, "%s", T(TKEY("status_made"), "LOD was made at this launch."));
		break;
	case Outcome::UpToDate:
		ImGui::TextColored(palette.SuccessColor, "%s", T(TKEY("status_up_to_date"), "LOD is up to date."));
		break;
	case Outcome::OtherLOD:
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_other"), "No LOD was made, because your load order has another program's:"));
		ImGui::TextWrapped("%s", status.detail.c_str());
		break;
	case Outcome::Stopped:
		ImGui::TextColored(palette.Error, "%s", T(TKEY("status_stopped"), "LOD wasn't finished:"));
		ImGui::TextWrapped("%s", status.detail.c_str());
		break;
	}
	if (!status.plugins.empty()) {
		ImGui::TextUnformatted(T(TKEY("status_plugins"), "Plugins loaded last:"));
		for (const auto& plugin : status.plugins)
			ImGui::BulletText("%s", plugin.c_str());
	}
	if (!status.problem.empty()) {
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_dynamic"), "Dynamic LOD wasn't made:"));
		ImGui::TextWrapped("%s", status.problem.c_str());
	}
	if (status.largeReferences == false)
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_large_references"), "Large references aren't fixed: this version of the game, or another mod, has different code."));
}

void RuntimeDynamicLOD::DrawSettings()
{
	DrawStatus();
	ImGui::Spacing();

	const auto checkbox = [](const char* a_label, bool& a_value, const char* a_tooltip) {
		ImGui::Checkbox(a_label, &a_value);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_tooltip);
	};

	ImGui::TextColored(globals::menu->GetTheme().StatusPalette.RestartNeeded, "%s", T(TKEY("restart"), "Changes apply the next time the game starts."));

	checkbox(T(TKEY("make_lod"), "Make LOD When the Game Starts"), settings.MakeLOD,
		T(TKEY("make_lod_tooltip"),
			"Makes LOD before the game loads its plugins, if the load order, its files or a setting below changed.\n"
			"The first time takes longest. It's left alone while DynDOLOD's or Oculory's plugins are active.\n"
			"Keep this on in a game with dynamic LOD, since its saves need the plugins."));

	ImGui::SeparatorText(T(TKEY("contents"), "LOD"));
	ImGui::BeginDisabled(!settings.MakeLOD);
	checkbox(T(TKEY("terrain"), "Terrain"), settings.Terrain, T(TKEY("terrain_tooltip"), "Meshes and textures of the distant landscape and water."));
	checkbox(T(TKEY("objects"), "Objects"), settings.Objects, T(TKEY("objects_tooltip"), "Distant buildings, rocks and other objects. Models without LOD are simplified."));
	checkbox(T(TKEY("trees"), "Trees"), settings.Trees, T(TKEY("trees_tooltip"), "Distant trees. Billboards are rendered for trees without one."));
	checkbox(T(TKEY("grass"), "Grass"), settings.Grass, T(TKEY("grass_tooltip"), "Distant grass. Needs a grass cache made by No Grass In Objects."));
	checkbox(T(TKEY("occlusion"), "Occlusion Data"), settings.Occlusion, T(TKEY("occlusion_tooltip"), "Tells the game which distant LOD each cell can't see, so it isn't drawn."));
	ImGui::BeginDisabled(!settings.Objects);
	checkbox(T(TKEY("glowing_windows"), "Glowing Windows"), settings.GlowingWindows, T(TKEY("glowing_windows_tooltip"), "Adds distant windows that light up at night. Needs models for them, such as those of DynDOLOD Resources."));
	ImGui::EndDisabled();

	checkbox(T(TKEY("dynamic_lod"), "Dynamic LOD"), settings.DynamicLOD,
		T(TKEY("dynamic_lod_tooltip"), "Adds references that appear and disappear with distance. DynDOLOD NG's runtime shows them, so without it only static LOD is made."));
	ImGui::BeginDisabled(!settings.DynamicLOD);
	checkbox(T(TKEY("fake_lights"), "Fake Lights"), settings.FakeLights, T(TKEY("fake_lights_tooltip"), "Adds a glow at distant lights that reach far. Needs DynDOLOD Resources."));
	ImGui::BeginDisabled(!settings.Objects);
	checkbox(T(TKEY("large_trees"), "Full Trees in the Distance"), settings.LargeTrees,
		T(TKEY("large_trees_tooltip"), "Makes big trees large references, so their full models show as far as uLargeRefLODGridSize reaches.\nMany more full trees are drawn, which costs performance."));
	ImGui::EndDisabled();
	ImGui::EndDisabled();

	ImGui::InputText(T(TKEY("worldspaces"), "Worldspaces"), &settings.Worldspaces);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("worldspaces_tooltip"), "EditorIDs of the worldspaces that get LOD, separated by commas, such as Tamriel. Empty for all that have LOD."));

	ImGui::BeginDisabled(remakeQueued);
	if (Util::Button(T(TKEY("remake"), "Remake LOD at the Next Launch"))) {
		std::error_code error;
		std::filesystem::remove(StatePath(), error);
		remakeQueued = !error;
		if (error)
			logger::error("[Runtime Dynamic LOD] Can't remove {}: {}", StatePath().string(), error.message());
	}
	ImGui::EndDisabled();
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("engine"), "Engine"));
	checkbox(T(TKEY("fix_large_references"), "Fix Large References"), settings.FixLargeReferences,
		T(TKEY("fix_large_references_tooltip"),
			"Hides the LOD of large references once their full models are there, also in cells with deleted, disabled or overridden ones,\n"
			"where the game leaves it visible and it flickers. Works with any LOD, not only what's made here."));
}

#undef I18N_KEY_PREFIX
