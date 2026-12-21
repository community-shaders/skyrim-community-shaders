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
#include <thread>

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
	FixLargeReferences,
	Quality,
	SeasonWinter,
	SeasonSpring,
	SeasonSummer,
	SeasonAutumn,
	StochasticTerrain,
	TerrainBrightness,
	UnderwaterDepth,
	SimplifyMissing,
	PreferPluginLOD,
	RemoveHiddenFaces,
	TransparentEdges,
	TreeBillboards,
	TreeModels,
	LargeTreeSize,
	TreeCrownBrightness,
	TreeTrunkBrightness,
	GrassDensity,
	GrassMode,
	OcclusionQuality,
	NearGrid,
	FarGrid,
	Threads)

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
		RESTART_FIELD(FixLargeReferences, "Fix Large References"),
		RESTART_FIELD(Quality, "LOD Quality"),
		RESTART_FIELD(SeasonWinter, "Winter"),
		RESTART_FIELD(SeasonSpring, "Spring"),
		RESTART_FIELD(SeasonSummer, "Summer"),
		RESTART_FIELD(SeasonAutumn, "Autumn"),
		RESTART_FIELD(StochasticTerrain, "Blend Terrain Textures"),
		RESTART_FIELD(TerrainBrightness, "Terrain Brightness"),
		RESTART_FIELD(UnderwaterDepth, "Lower Terrain Under Water"),
		RESTART_FIELD(SimplifyMissing, "Simplify Models Without LOD"),
		RESTART_FIELD(PreferPluginLOD, "Prefer Plugins' LOD Models"),
		RESTART_FIELD(RemoveHiddenFaces, "Remove Faces Under the Terrain"),
		RESTART_FIELD(TransparentEdges, "Transparent Edges"),
		RESTART_FIELD(TreeBillboards, "Tree Billboards"),
		RESTART_FIELD(TreeModels, "3D Tree LOD"),
		RESTART_FIELD(LargeTreeSize, "Full Tree Size"),
		RESTART_FIELD(TreeCrownBrightness, "Crown Brightness"),
		RESTART_FIELD(TreeTrunkBrightness, "Trunk Brightness"),
		RESTART_FIELD(GrassDensity, "Grass Density"),
		RESTART_FIELD(GrassMode, "Grass LOD Starts At"),
		RESTART_FIELD(OcclusionQuality, "Occlusion Quality"),
		RESTART_FIELD(NearGrid, "Near Grid"),
		RESTART_FIELD(FarGrid, "Far Grid"),
		RESTART_FIELD(Threads, "Threads")
	};
#undef RESTART_FIELD

	// Parts of a CS-LOD request that replace the settings', such as rules for which objects get LOD.
	constexpr std::string_view kRequestFileName = "RuntimeDynamicLOD.request.json";

	/** @brief What the LOD was last made from; without it, it's made again. */
	std::filesystem::path StatePath()
	{
		return Util::PathHelpers::GetCommunityShaderPath() / "RuntimeDynamicLOD.state.json";
	}

#ifdef RUNTIME_LOD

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

	/** @brief Texture sizes and mesh detail of a LOD Quality level, over CS-LOD's defaults (Medium). */
	struct QualityLevel
	{
		std::array<int, 4> terrainTextures;  ///< per terrain level: LOD4, 8, 16, 32
		float terrainError;                  ///< times CS-LOD's height errors
		int objectTile;
		int billboard;
	};
	constexpr std::array<QualityLevel, 4> kQualityLevels{ {
		{ { 256, 128, 128, 64 }, 1.5f, 512, 128 },
		{ { 512, 256, 256, 128 }, 1.0f, 1024, 256 },
		{ { 512, 256, 256, 512 }, 0.75f, 1024, 512 },  // Dragonborn's Fate's xLODGen terrain sizes
		{ { 2048, 1024, 512, 512 }, 0.5f, 2048, 512 },
	} };

	constexpr std::array kAverageColors{ "off", "create", "force" };
	constexpr std::array kTreeBillboards{ "missing", "always", "never" };
	constexpr std::array kTreeModels{ "off", "missing", "all" };

	template <class T, std::size_t N>
	T Pick(const std::array<T, N>& a_values, int a_index)
	{
		return a_values[static_cast<std::size_t>(std::clamp(a_index, 0, static_cast<int>(N) - 1))];
	}

	int Odd(int a_value, int a_min, int a_max)
	{
		return std::clamp(a_value, a_min, a_max) | 1;
	}

	std::string MakeRequest(const Settings& a_settings)
	{
		const auto& quality = Pick(kQualityLevels, a_settings.Quality);
		json request;
		auto& terrain = request["terrain"];
		terrain["enabled"] = a_settings.Terrain;
		terrain["diffuseSize"] = quality.terrainTextures;
		terrain["normalSize"] = quality.terrainTextures;
		terrain["maxError"] = { 64.0f * quality.terrainError, 128.0f * quality.terrainError, 256.0f * quality.terrainError, 512.0f * quality.terrainError };
		terrain["stochastic"] = a_settings.StochasticTerrain;
		terrain["diffuseGain"] = std::clamp(a_settings.TerrainBrightness, 0.5f, 4.0f);
		terrain["waterDelta"] = std::clamp(a_settings.UnderwaterDepth, 0.0f, 512.0f);

		auto& objects = request["objects"];
		objects["enabled"] = a_settings.Objects;
		objects["lodTileSize"] = quality.objectTile;
		objects["generateMissing"] = a_settings.SimplifyMissing;
		objects["preferRecordLod"] = a_settings.PreferPluginLOD;
		objects["hiddenFaceLevels"] = a_settings.RemoveHiddenFaces ? std::vector<int>{ 4, 8, 16 } : std::vector<int>{};
		objects["averageColor"] = Pick(kAverageColors, a_settings.TransparentEdges);
		objects["windows"] = a_settings.GlowingWindows;
		objects["windowsHigh"] = a_settings.GlowingWindows && a_settings.DynamicLOD;
		objects["fakeLights"] = a_settings.FakeLights && a_settings.DynamicLOD;
		objects["treeLargeReferences"] = a_settings.LargeTrees && a_settings.Objects && a_settings.DynamicLOD;
		objects["treeLargeReferenceSize"] = std::clamp(a_settings.LargeTreeSize, 100.0f, 2000.0f);

		auto& trees = request["trees"];
		trees["enabled"] = a_settings.Trees;
		trees["billboardSize"] = quality.billboard;
		trees["billboards"] = Pick(kTreeBillboards, a_settings.TreeBillboards);
		trees["models"] = Pick(kTreeModels, a_settings.TreeModels);
		trees["crownBrightness"] = std::clamp(a_settings.TreeCrownBrightness, 0.1f, 3.0f);
		trees["trunkBrightness"] = std::clamp(a_settings.TreeTrunkBrightness, 0.1f, 3.0f);

		request["grass"]["enabled"] = a_settings.Grass;
		request["grass"]["density"] = std::clamp(a_settings.GrassDensity, 1.0f, 100.0f);
		request["grass"]["mode"] = std::clamp(a_settings.GrassMode, 1, 2);

		request["occlusion"]["enabled"] = a_settings.Occlusion;
		request["occlusion"]["quality"] = std::clamp(a_settings.OcclusionQuality, 1, 3);

		const auto nearGrid = Odd(a_settings.NearGrid, 5, 31);
		request["dynamic"]["ng"]["nearGrid"] = nearGrid;
		request["dynamic"]["ng"]["farGrid"] = Odd(std::max(a_settings.FarGrid, nearGrid), nearGrid, 61);

		std::vector<std::string> seasons;
		for (const auto& [on, code] : { std::pair{ a_settings.SeasonWinter, "WIN" }, { a_settings.SeasonSpring, "SPR" }, { a_settings.SeasonSummer, "SUM" }, { a_settings.SeasonAutumn, "AUT" } })
			if (on)
				seasons.emplace_back(code);
		request["seasons"] = seasons;
		request["threads"] = std::max(a_settings.Threads, 0);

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

		const auto path = Util::PathHelpers::GetCommunityShaderPath() / kRequestFileName;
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

void RuntimeDynamicLOD::DrawOtherLODTools()
{
	// Open by default while another tool's LOD keeps this feature from running.
	if (!ImGui::CollapsingHeader(T(TKEY("other_tools"), "DynDOLOD and Other LOD Tools"), status.outcome == Outcome::OtherLOD ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None))
		return;

	const auto& palette = globals::menu->GetTheme().StatusPalette;
	if (GetModuleHandleW(L"DynDOLOD.dll"))
		ImGui::TextColored(palette.SuccessColor, "%s", T(TKEY("dyndolod_runtime_found"), "DynDOLOD NG's runtime is installed: dynamic LOD can be made."));
	else
		ImGui::TextColored(palette.InfoColor, "%s", T(TKEY("dyndolod_runtime_missing"), "DynDOLOD NG's runtime isn't installed: only static LOD is made."));

	ImGui::BulletText("%s", T(TKEY("other_tools_output"), "DynDOLOD or Oculory output"));
	ImGui::Indent();
	ImGui::TextWrapped("%s", T(TKEY("other_tools_output_text"),
								 "While DynDOLOD.esm, DynDOLOD.esp or Oculory LOD.esp made by them is active, nothing is made here and their LOD is used. "
								 "To use this feature instead, disable their output mod. To keep theirs, turn off Make LOD When the Game Starts.\n"
								 "Dynamic LOD made here writes its own DynDOLOD.esm and DynDOLOD.esp, which DynDOLOD NG's runtime reads; those are this feature's."));
	ImGui::Unindent();

	ImGui::BulletText("%s", T(TKEY("other_tools_runtime"), "DynDOLOD DLL NG and DynDOLOD Resources"));
	ImGui::Indent();
	ImGui::TextWrapped("%s", T(TKEY("other_tools_runtime_text"),
								 "These aren't output: keep them installed. The DLL shows the dynamic LOD made here, and the resources provide models for "
								 "glowing windows and fake lights. Without the DLL, Dynamic LOD is skipped and static LOD is made."));
	ImGui::Unindent();

	ImGui::BulletText("%s", T(TKEY("other_tools_saves"), "Saves"));
	ImGui::Indent();
	ImGui::TextWrapped("%s", T(TKEY("other_tools_saves_text"),
								 "A save made with dynamic LOD needs its plugins. Keep this feature and Make LOD on for that playthrough, "
								 "and don't switch it between this feature's LOD and DynDOLOD's."));
	ImGui::Unindent();

	ImGui::BulletText("%s", T(TKEY("other_tools_xlodgen"), "xLODGen and LOD texture mods"));
	ImGui::Indent();
	ImGui::TextWrapped("%s", T(TKEY("other_tools_xlodgen_text"),
								 "Terrain and object LOD made here replace theirs where both exist. Turn off Terrain or Objects to keep theirs."));
	ImGui::Unindent();
}

namespace
{
	void Tooltip(const char* a_text)
	{
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_text);
	}

	void Checkbox(const char* a_label, bool& a_value, const char* a_tooltip)
	{
		ImGui::Checkbox(a_label, &a_value);
		Tooltip(a_tooltip);
	}

	/** @brief A combo over translated item names; a_tooltip explains every choice. */
	void Choice(const char* a_label, int& a_value, std::initializer_list<const char*> a_items, const char* a_tooltip)
	{
		const std::vector<const char*> items(a_items);
		a_value = std::clamp(a_value, 0, static_cast<int>(items.size()) - 1);
		ImGui::Combo(a_label, &a_value, items.data(), static_cast<int>(items.size()));
		Tooltip(a_tooltip);
	}
}

void RuntimeDynamicLOD::DrawSettings()
{
	DrawStatus();
	ImGui::Spacing();
	ImGui::TextColored(globals::menu->GetTheme().StatusPalette.RestartNeeded, "%s", T(TKEY("restart"), "Changes apply the next time the game starts."));

	Checkbox(T(TKEY("make_lod"), "Make LOD When the Game Starts"), settings.MakeLOD,
		T(TKEY("make_lod_tooltip"),
			"Makes distant LOD for your load order before the game loads its plugins, but only when the load order, its files\n"
			"or a setting here changed since last time. Otherwise the check takes about a second.\n"
			"The first time takes longest (several minutes on a large load order); a window shows the progress and can skip it.\n"
			"Does the job of running DynDOLOD, TexGen and xLODGen yourself."));

	ImGui::BeginDisabled(!settings.MakeLOD);

	ImGui::SeparatorText(T(TKEY("presets"), "Presets"));
	DrawPresets();

	ImGui::SeparatorText(T(TKEY("contents"), "What to Make"));
	if (ImGui::BeginTable("##RuntimeLODContents", 2, ImGuiTableFlags_SizingStretchSame)) {
		ImGui::TableNextColumn();
		Checkbox(T(TKEY("terrain"), "Terrain"), settings.Terrain,
			T(TKEY("terrain_tooltip"), "Meshes and textures of the distant landscape, as xLODGen's terrain LOD.\nTurn off to keep terrain LOD from another mod."));
		ImGui::TableNextColumn();
		Checkbox(T(TKEY("objects"), "Objects"), settings.Objects,
			T(TKEY("objects_tooltip"), "Distant buildings, rocks, bridges and other large objects, as DynDOLOD's object LOD.\nTheir textures are packed into one atlas, as TexGen does."));
		ImGui::TableNextColumn();
		Checkbox(T(TKEY("trees"), "Trees"), settings.Trees,
			T(TKEY("trees_tooltip"), "Distant trees, as DynDOLOD's tree LOD.\nTrees without a billboard get one rendered from their model."));
		ImGui::TableNextColumn();
		Checkbox(T(TKEY("grass"), "Grass"), settings.Grass,
			T(TKEY("grass_tooltip"), "Distant grass, as DynDOLOD's grass LOD.\nNeeds a grass cache made with No Grass In Objects; without one there's nothing to make."));
		ImGui::TableNextColumn();
		Checkbox(T(TKEY("occlusion"), "Occlusion Data"), settings.Occlusion,
			T(TKEY("occlusion_tooltip"), "Tells the game which distant LOD each cell can't see, so it isn't drawn.\nSaves GPU time in hilly areas; makes the first run longer."));
		ImGui::TableNextColumn();
		ImGui::BeginDisabled(!settings.Objects);
		Checkbox(T(TKEY("glowing_windows"), "Glowing Windows"), settings.GlowingWindows,
			T(TKEY("glowing_windows_tooltip"), "Distant windows that light up at night.\nNeeds window LOD models, such as those of DynDOLOD Resources SE."));
		ImGui::EndDisabled();
		ImGui::EndTable();
	}

	Choice(T(TKEY("quality"), "LOD Quality"), settings.Quality,
		{ T(TKEY("quality_low"), "Low"), T(TKEY("quality_medium"), "Medium"), T(TKEY("quality_high"), "High"), T(TKEY("quality_ultra"), "Ultra") },
		T(TKEY("quality_tooltip"),
			"Texture sizes and mesh detail of the LOD.\n"
			"Low: smallest files, least VRAM, blurrier distance.\n"
			"Medium: the defaults; suits 1080p and 1440p, as DynDOLOD's 1024 max LOD tile size.\n"
			"High: more terrain detail, sharper tree billboards and a sharper world map (LOD32), as Dragonborn's Fate's LOD guide.\n"
			"Ultra: the sharpest, for 4K (2048 tiles); more VRAM, disk space and a longer first run."));

	ImGui::InputText(T(TKEY("worldspaces"), "Worldspaces"), &settings.Worldspaces);
	Tooltip(T(TKEY("worldspaces_tooltip"),
		"EditorIDs of the worldspaces that get LOD, separated by commas, such as Tamriel, DLC2SolstheimWorld.\n"
		"Empty for every worldspace that has LOD settings; fewer makes the first run shorter."));

	ImGui::TextUnformatted(T(TKEY("seasons"), "Seasons"));
	Tooltip(T(TKEY("seasons_tooltip"), "Extra object and tree LOD for Seasons of Skyrim, which a seasons mod switches to.\nOnly tick the seasons your mods have; each adds to the run and to disk space."));
	ImGui::SameLine();
	Checkbox(T(TKEY("season_winter"), "Winter"), settings.SeasonWinter, T(TKEY("season_winter_tooltip"), "Snow-covered LOD for winter (WIN)."));
	ImGui::SameLine();
	Checkbox(T(TKEY("season_spring"), "Spring"), settings.SeasonSpring, T(TKEY("season_spring_tooltip"), "LOD for spring (SPR)."));
	ImGui::SameLine();
	Checkbox(T(TKEY("season_summer"), "Summer"), settings.SeasonSummer, T(TKEY("season_summer_tooltip"), "LOD for summer (SUM)."));
	ImGui::SameLine();
	Checkbox(T(TKEY("season_autumn"), "Autumn"), settings.SeasonAutumn, T(TKEY("season_autumn_tooltip"), "LOD for autumn (AUT)."));

	ImGui::SeparatorText(T(TKEY("dynamic_section"), "Dynamic LOD"));
	Checkbox(T(TKEY("dynamic_lod"), "Dynamic LOD"), settings.DynamicLOD,
		T(TKEY("dynamic_lod_tooltip"),
			"References that switch between full models and LOD with distance: windmills, glowing windows at night,\n"
			"flags and other things static LOD can't show. Needs DynDOLOD DLL NG; without it only static LOD is made.\n"
			"Saves made with it need its plugins: keep it on for that playthrough."));
	ImGui::BeginDisabled(!settings.DynamicLOD);
	Checkbox(T(TKEY("fake_lights"), "Fake Lights"), settings.FakeLights,
		T(TKEY("fake_lights_tooltip"), "A soft glow at distant light sources that reach far, such as city lights at night.\nNeeds DynDOLOD Resources SE."));
	ImGui::BeginDisabled(!settings.Objects);
	Checkbox(T(TKEY("large_trees"), "Full Trees in the Distance"), settings.LargeTrees,
		T(TKEY("large_trees_tooltip"),
			"Makes big trees large references, so their full models show as far as uLargeRefLODGridSize reaches,\n"
			"as DynDOLOD's Large tree LOD option. Many more full trees are drawn, which costs performance."));
	ImGui::EndDisabled();
	ImGui::EndDisabled();

	if (ImGui::CollapsingHeader(T(TKEY("advanced"), "Advanced")))
		DrawAdvanced();

	ImGui::Spacing();
	ImGui::BeginDisabled(remakeQueued);
	if (Util::Button(T(TKEY("remake"), "Remake LOD at the Next Launch"))) {
		std::error_code error;
		std::filesystem::remove(StatePath(), error);
		remakeQueued = !error;
		if (error)
			logger::error("[Runtime Dynamic LOD] Can't remove {}: {}", StatePath().string(), error.message());
	}
	ImGui::EndDisabled();
	Tooltip(T(TKEY("remake_tooltip"), "Makes all the LOD again at the next start, even if nothing changed.\nUse it if distant LOD looks wrong after changing mods by hand."));

	ImGui::EndDisabled();

	DrawOtherLODTools();

	ImGui::SeparatorText(T(TKEY("engine"), "Engine"));
	Checkbox(T(TKEY("fix_large_references"), "Fix Large References"), settings.FixLargeReferences,
		T(TKEY("fix_large_references_tooltip"),
			"Hides the LOD of large references once their full models are there, also in cells with deleted, disabled or overridden ones,\n"
			"where the game leaves it visible and it flickers. Works with any LOD, not only what's made here."));
}

void RuntimeDynamicLOD::DrawPresets()
{
	// Each sets what a typical DynDOLOD setup picks; worldspaces, seasons, grass and the engine fix are the user's own.
	const auto apply = [&](int a_quality, bool a_ultraTrees, bool a_extras, bool a_occlusion) {
		settings.Quality = a_quality;
		settings.Terrain = settings.Objects = settings.Trees = settings.DynamicLOD = true;
		settings.TreeModels = a_ultraTrees ? 1 : 0;
		settings.TreeBillboards = 0;
		settings.GlowingWindows = settings.FakeLights = a_extras;
		settings.LargeTrees = false;
		settings.Occlusion = a_occlusion;
		settings.OcclusionQuality = 2;
		settings.NearGrid = 11;
		settings.FarGrid = 21;
	};
	if (ImGui::BeginTable("##RuntimeLODPresets", 3, ImGuiTableFlags_SizingStretchSame)) {
		ImGui::TableNextColumn();
		if (Util::Button(T(TKEY("preset_performance"), "Performance"), ImVec2(-FLT_MIN, 0)))
			apply(0, false, false, true);
		Tooltip(T(TKEY("preset_performance_tooltip"),
			"Low quality, billboard trees, no glowing windows or fake lights, and occlusion data so hidden LOD isn't drawn.\n"
			"For low VRAM (under 6 GB) or older GPUs."));
		ImGui::TableNextColumn();
		if (Util::Button(T(TKEY("preset_balanced"), "Balanced"), ImVec2(-FLT_MIN, 0)))
			apply(1, false, false, false);
		Tooltip(T(TKEY("preset_balanced_tooltip"), "Medium quality, billboard trees and dynamic LOD: the defaults, and the quickest first run."));
		ImGui::TableNextColumn();
		if (Util::Button(T(TKEY("preset_quality"), "Quality"), ImVec2(-FLT_MIN, 0)))
			apply(2, true, true, true);
		Tooltip(T(TKEY("preset_quality_tooltip"),
			"Dragonborn's Fate's DynDOLOD setup: High quality, 3D tree LOD (DynDOLOD's Ultra trees), glowing windows,\n"
			"fake lights, occlusion data and dynamic LOD grids of 11 and 21. Needs DynDOLOD Resources SE.\n"
			"3D trees use noticeably more VRAM; the first run takes longest."));
		ImGui::EndTable();
	}
	ImGui::TextColored(globals::menu->GetTheme().StatusPalette.Disable, "%s",
		T(TKEY("presets_note"), "A preset sets the options below; change any of them afterwards."));
}

void RuntimeDynamicLOD::DrawAdvanced()
{
	ImGui::TextWrapped("%s", T(TKEY("advanced_note"), "The defaults suit most load orders. Hover over a setting to see what it changes and its DynDOLOD equivalent."));

	ImGui::SeparatorText(T(TKEY("advanced_terrain"), "Terrain"));
	ImGui::BeginDisabled(!settings.Terrain);
	Checkbox(T(TKEY("stochastic"), "Blend Terrain Textures"), settings.StochasticTerrain,
		T(TKEY("stochastic_tooltip"), "Bakes landscape textures with stochastic tiling and blending, so distant ground doesn't show repeating tiles."));
	ImGui::SliderFloat(T(TKEY("terrain_brightness"), "Terrain Brightness"), &settings.TerrainBrightness, 0.5f, 4.0f, "%.2f");
	Tooltip(T(TKEY("terrain_brightness_tooltip"), "How much brighter terrain LOD textures are baked than the landscape textures, which the game's shaders light up.\nRaise it if distant ground looks darker than near ground. Default 2.15."));
	ImGui::SliderFloat(T(TKEY("underwater_depth"), "Lower Terrain Under Water"), &settings.UnderwaterDepth, 0.0f, 512.0f, "%.0f");
	Tooltip(T(TKEY("underwater_depth_tooltip"), "How far terrain under water is lowered, in game units, so it doesn't poke through distant water.\nDefault 64."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("advanced_objects"), "Objects"));
	ImGui::BeginDisabled(!settings.Objects);
	Checkbox(T(TKEY("simplify_missing"), "Simplify Models Without LOD"), settings.SimplifyMissing,
		T(TKEY("simplify_missing_tooltip"), "Objects flagged for LOD that have no LOD model get one simplified from their full model.\nTurn off to leave such objects out, as DynDOLOD does without its LOD model library."));
	Checkbox(T(TKEY("prefer_plugin_lod"), "Prefer Plugins' LOD Models"), settings.PreferPluginLOD,
		T(TKEY("prefer_plugin_lod_tooltip"), "Uses the LOD models a plugin's records name over those found by file name in meshes\\lod.\nOff matches DynDOLOD, where LOD model mods win."));
	Checkbox(T(TKEY("remove_hidden_faces"), "Remove Faces Under the Terrain"), settings.RemoveHiddenFaces,
		T(TKEY("remove_hidden_faces_tooltip"), "Leaves out the parts of LOD models buried in the landscape, so LOD is smaller and faster to draw."));
	Choice(T(TKEY("transparent_edges"), "Transparent Edges"), settings.TransparentEdges,
		{ T(TKEY("transparent_edges_off"), "As They Are"), T(TKEY("transparent_edges_create"), "Fill When Missing"), T(TKEY("transparent_edges_force"), "Always Fill") },
		T(TKEY("transparent_edges_tooltip"),
			"Colour of the see-through pixels around leaves, fences and other cut-out textures, which mipmaps blend in at a distance.\n"
			"As They Are: unchanged. Fill When Missing: the texture's average colour where it has none.\n"
			"Always Fill: the average colour everywhere. Filling stops dark or white outlines (DynDOLOD's ObjectLODCreateAverageColor)."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("advanced_trees"), "Trees"));
	ImGui::BeginDisabled(!settings.Trees);
	Choice(T(TKEY("tree_billboards"), "Tree Billboards"), settings.TreeBillboards,
		{ T(TKEY("tree_billboards_missing"), "Render Missing"), T(TKEY("tree_billboards_always"), "Render All"), T(TKEY("tree_billboards_never"), "Never Render") },
		T(TKEY("tree_billboards_tooltip"),
			"Billboards are the flat pictures of trees in the distance.\n"
			"Render Missing: only for trees whose mod has none. Render All: also replaces shipped ones, so all match your tree mods.\n"
			"Never Render: trees without a billboard get no LOD."));
	Choice(T(TKEY("tree_models"), "3D Tree LOD"), settings.TreeModels,
		{ T(TKEY("tree_models_off"), "Off"), T(TKEY("tree_models_missing"), "Make Missing"), T(TKEY("tree_models_all"), "Make All") },
		T(TKEY("tree_models_tooltip"),
			"Simplified 3D models for distant trees instead of billboards, as DynDOLOD's Ultra tree LOD.\n"
			"Make Missing: for trees without a shipped 3D LOD model. Make All: replaces shipped ones too.\n"
			"Looks better from above and at an angle; costs more GPU time than billboards."));
	ImGui::SliderFloat(T(TKEY("crown_brightness"), "Crown Brightness"), &settings.TreeCrownBrightness, 0.1f, 3.0f, "%.2f");
	Tooltip(T(TKEY("crown_brightness_tooltip"), "Brightness of the leaves of tree LOD. Lower it if distant forests look lighter than near ones."));
	ImGui::SliderFloat(T(TKEY("trunk_brightness"), "Trunk Brightness"), &settings.TreeTrunkBrightness, 0.1f, 3.0f, "%.2f");
	Tooltip(T(TKEY("trunk_brightness_tooltip"), "Brightness of the trunks and branches of tree LOD."));
	ImGui::BeginDisabled(!(settings.LargeTrees && settings.DynamicLOD && settings.Objects));
	ImGui::SliderFloat(T(TKEY("large_tree_size"), "Full Tree Size"), &settings.LargeTreeSize, 100.0f, 2000.0f, "%.0f");
	Tooltip(T(TKEY("large_tree_size_tooltip"), "With Full Trees in the Distance, trees at least this large (radius, game units) keep their full model.\nLower shows more full trees and costs more. DynDOLOD's TreeLargeRefSize, default 400."));
	ImGui::EndDisabled();
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("advanced_grass"), "Grass"));
	ImGui::BeginDisabled(!settings.Grass);
	ImGui::SliderFloat(T(TKEY("grass_density"), "Grass Density"), &settings.GrassDensity, 1.0f, 100.0f, "%.0f%%");
	Tooltip(T(TKEY("grass_density_tooltip"), "The share of cached grass that gets a distant billboard. Higher looks fuller and costs memory and GPU time.\nDynDOLOD suggests 50 or less with HD grass billboards, 33 or less for very dense grass. Default 20."));
	Choice(T(TKEY("grass_mode"), "Grass LOD Starts At"), settings.GrassMode,
		{ T(TKEY("grass_mode_1"), "Loaded Cells"), T(TKEY("grass_mode_2"), "Large Reference Grid") },
		T(TKEY("grass_mode_tooltip"),
			"Where grass LOD takes over from real grass.\n"
			"Loaded Cells: at the edge of the loaded cells (DynDOLOD's Mode 1).\n"
			"Large Reference Grid: further out, when No Grass In Objects draws real grass that far (Mode 2).\nMust match DynDOLODGrassMode in No Grass In Objects' settings."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("advanced_occlusion"), "Occlusion"));
	ImGui::BeginDisabled(!settings.Occlusion);
	Choice(T(TKEY("occlusion_quality"), "Occlusion Quality"), settings.OcclusionQuality,
		{ T(TKEY("occlusion_quality_1"), "Low"), T(TKEY("occlusion_quality_2"), "Medium"), T(TKEY("occlusion_quality_3"), "High") },
		T(TKEY("occlusion_quality_tooltip"),
			"How many viewpoints in each cell are tested: Low its centre, Medium centre and corners, High sixteen.\n"
			"Medium is DynDOLOD's default; High compares far more samples, hides more LOD and can make the run many times longer."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("advanced_dynamic"), "Dynamic LOD Grids"));
	ImGui::BeginDisabled(!settings.DynamicLOD);
	if (ImGui::SliderInt(T(TKEY("near_grid"), "Near Grid"), &settings.NearGrid, 5, 31))
		settings.NearGrid |= 1;
	Tooltip(T(TKEY("near_grid_tooltip"), "Cells across, around the player, where dynamic LOD shows its nearer models. Odd numbers only.\nDynDOLOD's NearGridsToLoad, default 11."));
	if (ImGui::SliderInt(T(TKEY("far_grid"), "Far Grid"), &settings.FarGrid, 5, 61))
		settings.FarGrid |= 1;
	settings.FarGrid = std::max(settings.FarGrid, settings.NearGrid);
	Tooltip(T(TKEY("far_grid_tooltip"), "Cells across where dynamic LOD shows at all. At least the near grid; larger costs more CPU.\nDynDOLOD's FarGridsToLoad, default 21. Larger grids cost far more than they look."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("advanced_performance"), "Generation"));
	ImGui::SliderInt(T(TKEY("threads"), "Threads"), &settings.Threads, 0, static_cast<int>(std::max(1u, std::thread::hardware_concurrency())));
	Tooltip(T(TKEY("threads_tooltip"), "CPU threads the LOD run uses. 0 uses every core, which is fastest.\nLower it to keep the PC responsive while it runs."));

	ImGui::TextWrapped(T(TKEY("request_file_note"),
						   "Every other DynDOLOD option (LOD rules, child worldspaces, ignore lists) goes in %s beside the settings, as CS-LOD request JSON."),
		std::string(kRequestFileName).c_str());
}

#undef I18N_KEY_PREFIX
