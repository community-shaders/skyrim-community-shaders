#include "RuntimeDynamicLOD.h"

#include "IconsTabler.h"
#include "LinearLighting.h"
#include "Menu.h"
#include "Menu/Icons/helpers/IconFonts.h"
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
	Threads,
	OutputToMod,
	OutputMod,
	ModsFolder)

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
		RESTART_FIELD(Threads, "Threads"),
		RESTART_FIELD(OutputToMod, "Save LOD as a Mod"),
		RESTART_FIELD(OutputMod, "Mod Name"),
		RESTART_FIELD(ModsFolder, "Mods Folder")
	};
#undef RESTART_FIELD

	// Parts of a CS-LOD request that replace the settings', such as rules for which objects get LOD.
	constexpr std::string_view kRequestFileName = "RuntimeDynamicLOD.request.json";

	/** @brief What the LOD was last made from; without it, it's made again. */
	std::filesystem::path StatePath()
	{
		return Util::PathHelpers::GetCommunityShaderPath() / "RuntimeDynamicLOD.state.json";
	}

	/**
	 * @brief The mod manager's mods folder that this DLL is installed in, such as MO2's mods.
	 * The real path of the DLL's file, which MO2's virtual file system shows in Data, is <mods>/<mod>/SKSE/Plugins/<dll>;
	 * the mod is taken for MO2's when it has a meta.ini.
	 */
	std::optional<std::filesystem::path> FindModsFolder()
	{
		static const auto found = []() -> std::optional<std::filesystem::path> {
			HMODULE module = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&kRequestFileName), &module))
				return std::nullopt;
			std::wstring name(32768, L'\0');
			name.resize(GetModuleFileNameW(module, name.data(), static_cast<DWORD>(name.size())));
			const auto file = CreateFileW(name.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
			if (file == INVALID_HANDLE_VALUE)
				return std::nullopt;
			std::wstring real(32768, L'\0');
			real.resize(GetFinalPathNameByHandleW(file, real.data(), static_cast<DWORD>(real.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS));
			CloseHandle(file);
			if (real.starts_with(L"\\\\?\\UNC\\"))
				real = L"\\\\" + real.substr(8);
			else if (real.starts_with(L"\\\\?\\"))
				real = real.substr(4);
			const auto mod = std::filesystem::path(real).parent_path().parent_path().parent_path();
			std::error_code error;
			if (real.empty() || !std::filesystem::is_regular_file(mod / "meta.ini", error))
				return std::nullopt;
			return mod.parent_path();
		}();
		return found;
	}

	/** @brief The folder LOD goes into, or empty for Data. Throws when the mods folder isn't known. */
	std::filesystem::path OutputFolder(const RuntimeDynamicLOD::Settings& a_settings)
	{
		if (!a_settings.OutputToMod)
			return {};
		std::string name = a_settings.OutputMod;
		std::erase_if(name, [](char c) { return std::string_view("<>:\"/\\|?*").contains(c) || static_cast<unsigned char>(c) < 32; });
		name = pystring::strip(name, " .");
		if (name.empty())
			throw std::runtime_error("the output mod has no name");
		const auto mods = a_settings.ModsFolder.empty() ? FindModsFolder() : std::optional(std::filesystem::u8path(a_settings.ModsFolder));
		if (!mods)
			throw std::runtime_error("no mods folder was found; choose MO2's mods folder in the settings");
		return *mods / std::filesystem::u8path(name);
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

	/** @brief Makes the output mod's folder, with a meta.ini so that MO2 lists it as a mod. */
	void MakeModFolder(const std::filesystem::path& a_folder)
	{
		std::filesystem::create_directories(a_folder);
		if (std::filesystem::exists(a_folder / "meta.ini"))
			return;
		std::ofstream meta(a_folder / "meta.ini", std::ios::binary);
		meta << "[General]\r\nmodid=0\r\nversion=\r\ncomments=Made by Community Shaders' Runtime Dynamic LOD\r\n";
	}

	std::string ReadAll(const std::filesystem::path& a_path)
	{
		std::ifstream file(a_path, std::ios::binary);
		return { std::istreambuf_iterator<char>(file), {} };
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
		auto paths = GetPaths();
		paths.output = OutputFolder(settings);
		if (!paths.output.empty()) {
			MakeModFolder(paths.output);
			// Each output keeps its own record of what it was made from, so switching remakes it.
			paths.state = paths.output / StatePath().filename();
			logger::info("[Runtime Dynamic LOD] LOD goes into {}", paths.output.string());
		}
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
		if (!paths.output.empty()) {
			// The virtual file system shows a mod folder in Data only when it's active at launch.
			const auto list = ReadAll(paths.output / "oculory-lod.json");
			const auto seen = ReadAll(paths.data / "oculory-lod.json");
			status.hidden = !list.empty() && seen.empty();
			status.shadowed = !list.empty() && !seen.empty() && seen != list;
			if (status.hidden)
				logger::warn("[Runtime Dynamic LOD] {} isn't in Data: activate it in the mod manager and restart", paths.output.filename().string());
			if (status.shadowed)
				logger::warn("[Runtime Dynamic LOD] Other LOD in Data, such as in MO2's overwrite, wins over {}", paths.output.filename().string());
			if (status.hidden || std::ranges::any_of(prepared.plugins, [&](const std::string& a_name) { return !std::filesystem::exists(paths.data / a_name); }))
				return;
		}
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

	/** @brief A Tabler icon in the icon font, then text on the same line, both in a_color. */
	void IconText(const char* a_icon, const ImVec4& a_color, const char* a_text)
	{
		{
			Icons::FontGuard font(Icons::TI(a_icon));
			ImGui::TextColored(a_color, "%s", a_icon);
		}
		ImGui::SameLine();
		ImGui::TextColored(a_color, "%s", a_text);
	}

	/** @brief A checkbox with a one-line explanation under it and the full one on hover. */
	void Option(const char* a_label, bool& a_value, const char* a_hint, const char* a_tooltip)
	{
		Checkbox(a_label, a_value, a_tooltip);
		Util::SettingHint(a_hint);
	}

	/** @brief A combo over translated item names; a_tooltip explains every choice. */
	void Choice(const char* a_label, int& a_value, std::initializer_list<const char*> a_items, const char* a_tooltip)
	{
		const std::vector<const char*> items(a_items);
		a_value = std::clamp(a_value, 0, static_cast<int>(items.size()) - 1);
		Util::FitNextItemWithLabel(a_label);
		ImGui::Combo(a_label, &a_value, items.data(), static_cast<int>(items.size()));
		Tooltip(a_tooltip);
	}

	void SliderFloat(const char* a_label, float& a_value, float a_min, float a_max, const char* a_format, const char* a_tooltip)
	{
		Util::FitNextItemWithLabel(a_label);
		ImGui::SliderFloat(a_label, &a_value, a_min, a_max, a_format, ImGuiSliderFlags_AlwaysClamp);
		Tooltip(a_tooltip);
	}

	/**
	 * @brief A row of OptionCards of equal height.
	 * @return The index of the card clicked, or -1; o_click says whether its card or its action/corner button was.
	 */
	int CardRow(const char* a_id, std::span<const Util::OptionCardContent> a_cards, int a_selected, Util::OptionCardClick& o_click)
	{
		int clicked = -1;
		o_click = Util::OptionCardClick::None;
		if (!ImGui::BeginTable(a_id, static_cast<int>(a_cards.size()), ImGuiTableFlags_SizingStretchSame))
			return clicked;
		const auto count = static_cast<float>(a_cards.size());
		const float cellWidth = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().CellPadding.x * 2.0f * count) / count;
		float height = 0.0f;
		for (const auto& card : a_cards)
			height = std::max(height, Util::OptionCardHeight(card, cellWidth));
		for (int i = 0; i < static_cast<int>(a_cards.size()); ++i) {
			ImGui::TableNextColumn();
			ImGui::PushID(i);
			if (const auto click = Util::OptionCard("##Card", a_cards[i], i == a_selected, ImVec2(0.0f, height)); click != Util::OptionCardClick::None) {
				clicked = i;
				o_click = click;
			}
			ImGui::PopID();
		}
		ImGui::EndTable();
		return clicked;
	}
}

void RuntimeDynamicLOD::DrawStatusCard()
{
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	const char* icon = ICON_TI_INFO_CIRCLE;
	ImVec4 color = palette.Disable;
	const char* text = T(TKEY("status_not_run"), "No LOD was made at this launch.");
	switch (status.outcome) {
	case Outcome::Made:
		icon = ICON_TI_CIRCLE_CHECK;
		color = palette.SuccessColor;
		text = T(TKEY("status_made"), "LOD was made at this launch.");
		break;
	case Outcome::UpToDate:
		icon = ICON_TI_CIRCLE_CHECK;
		color = palette.SuccessColor;
		text = T(TKEY("status_up_to_date"), "LOD is up to date.");
		break;
	case Outcome::OtherLOD:
		icon = ICON_TI_ALERT_TRIANGLE;
		color = palette.Warning;
		text = T(TKEY("status_other"), "No LOD was made, because your load order has another program's:");
		break;
	case Outcome::Stopped:
		icon = ICON_TI_ALERT_TRIANGLE;
		color = palette.Error;
		text = T(TKEY("status_stopped"), "LOD wasn't finished:");
		break;
	default:
		break;
	}
	if (REL::Module::IsVR()) {
		icon = ICON_TI_ALERT_TRIANGLE;
		color = palette.Warning;
		text = T(TKEY("status_vr"), "Skyrim VR isn't supported.");
	}

	Util::SectionCard card("##RuntimeLODStatus", icon, T(TKEY("status_card"), "This Launch"));
	ImGui::TextColored(color, "%s", text);
	if (!status.detail.empty() && (status.outcome == Outcome::OtherLOD || status.outcome == Outcome::Stopped))
		ImGui::TextWrapped("%s", status.detail.c_str());
	if (!status.plugins.empty()) {
		ImGui::TextUnformatted(T(TKEY("status_plugins"), "Plugins loaded last:"));
		ImGui::SameLine();
		ImGui::TextColored(palette.InfoColor, "%s", pystring::join(", ", status.plugins).c_str());
	}
	if (!status.problem.empty()) {
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_dynamic"), "Dynamic LOD wasn't made:"));
		ImGui::TextWrapped("%s", status.problem.c_str());
	}
	if (status.hidden)
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_hidden"), "The LOD mod isn't active: activate it in your mod manager and restart the game."));
	if (status.shadowed)
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_shadowed"), "Other LOD wins over the LOD mod's: delete the old LOD in MO2's overwrite folder, or move that mod below it."));
	if (status.largeReferences == false)
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_large_references"), "Large references aren't fixed: this version of the game, or another mod, has different code."));

	ImGui::Spacing();
	Util::SettingColumns columns("##RuntimeLODStatusColumns", 2, 16.0f);
	Option(T(TKEY("make_lod"), "Make LOD When the Game Starts"), settings.MakeLOD,
		T(TKEY("make_lod_hint"), "Checks your load order at each start; remakes only what changed."),
		T(TKEY("make_lod_tooltip"),
			"Makes distant LOD for your load order before the game loads its plugins, but only when the load order, its files\n"
			"or a setting here changed since last time. Otherwise the check takes about a second.\n"
			"The first time takes longest (several minutes on a large load order); a window shows the progress and can skip it.\n"
			"Does the job of running DynDOLOD, TexGen and xLODGen yourself."));
	columns.Next();
	ImGui::BeginDisabled(remakeQueued || !settings.MakeLOD);
	if (Util::LabeledButton("##RuntimeLODRemake", Icons::TI(ICON_TI_REFRESH), T(TKEY("remake"), "Remake LOD at the Next Launch"))) {
		std::error_code error;
		std::filesystem::path state = StatePath();
		try {
			if (const auto output = OutputFolder(settings); !output.empty())
				state = output / state.filename();
		} catch (const std::exception&) {
		}
		std::filesystem::remove(state, error);
		remakeQueued = !error;
		if (error)
			logger::error("[Runtime Dynamic LOD] Can't remove {}: {}", state.string(), error.message());
	}
	ImGui::EndDisabled();
	Tooltip(T(TKEY("remake_tooltip"), "Makes all the LOD again at the next start, even if nothing changed.\nUse it if distant LOD looks wrong after changing mods by hand."));
	ImGui::TextColored(palette.RestartNeeded, "%s", T(TKEY("restart"), "Changes apply the next time the game starts."));
}

void RuntimeDynamicLOD::DrawPresets()
{
	struct Preset
	{
		int quality;
		bool ultraTrees, extras, occlusion;
	};
	constexpr std::array<Preset, 3> kPresets{ { { 0, false, false, true }, { 1, false, false, false }, { 2, true, true, true } } };
	// Each sets what a typical DynDOLOD setup picks; worldspaces, seasons, grass and the engine fix stay the user's own.
	const auto matches = [&](const Preset& a_preset) {
		return settings.Quality == a_preset.quality && settings.Terrain && settings.Objects && settings.Trees && settings.DynamicLOD &&
		       (settings.TreeModels == 1) == a_preset.ultraTrees && settings.TreeBillboards == 0 && settings.GlowingWindows == a_preset.extras &&
		       settings.FakeLights == a_preset.extras && !settings.LargeTrees && settings.Occlusion == a_preset.occlusion &&
		       settings.OcclusionQuality == 2 && settings.NearGrid == 11 && settings.FarGrid == 21;
	};
	const auto apply = [&](const Preset& a_preset) {
		settings.Quality = a_preset.quality;
		settings.Terrain = settings.Objects = settings.Trees = settings.DynamicLOD = true;
		settings.TreeModels = a_preset.ultraTrees ? 1 : 0;
		settings.TreeBillboards = 0;
		settings.GlowingWindows = settings.FakeLights = a_preset.extras;
		settings.LargeTrees = false;
		settings.Occlusion = a_preset.occlusion;
		settings.OcclusionQuality = 2;
		settings.NearGrid = 11;
		settings.FarGrid = 21;
	};

	const auto& palette = globals::menu->GetTheme().StatusPalette;
	std::array<Util::OptionCardContent, 3> cards{};
	cards[0] = { .icon = ICON_TI_GAUGE,
		.title = T(TKEY("preset_performance"), "Performance"),
		.status = T(TKEY("preset_performance_status"), "Low quality, billboard trees"),
		.statusColor = palette.Disable,
		.description = T(TKEY("preset_performance_tooltip"), "Smallest LOD, plus occlusion data so hidden LOD isn't drawn. For low VRAM (under 6 GB) or older GPUs.") };
	cards[1] = { .icon = ICON_TI_ADJUSTMENTS_HORIZONTAL,
		.title = T(TKEY("preset_balanced"), "Balanced"),
		.status = T(TKEY("preset_balanced_status"), "Medium quality, billboard trees"),
		.statusColor = palette.Disable,
		.description = T(TKEY("preset_balanced_tooltip"), "The defaults, and the quickest first run.") };
	cards[2] = { .icon = ICON_TI_SPARKLES,
		.title = T(TKEY("preset_quality"), "Quality"),
		.status = T(TKEY("preset_quality_status"), "High quality, 3D trees, glow"),
		.statusColor = palette.Disable,
		.description = T(TKEY("preset_quality_tooltip"),
			"Dragonborn's Fate's DynDOLOD setup: 3D tree LOD (DynDOLOD's Ultra trees), glowing windows, fake lights and occlusion. "
			"Needs DynDOLOD Resources SE; 3D trees use noticeably more VRAM.") };
	int selected = -1;
	for (int i = 0; i < static_cast<int>(kPresets.size()); ++i)
		if (matches(kPresets[i]))
			selected = i;
	if (selected < 0)
		Util::SettingHint(T(TKEY("presets_custom"), "Custom: your options differ from every preset."), false);

	Util::OptionCardClick click;
	if (const int clicked = CardRow("##RuntimeLODPresets", cards, selected, click); clicked >= 0)
		apply(kPresets[clicked]);
}

void RuntimeDynamicLOD::DrawLayers()
{
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	const char* on = T(TKEY("layer_on"), "On");
	const char* off = T(TKEY("layer_off"), "Off");
	const char* toggle = T(TKEY("layer_toggle"), "Turn this LOD on or off");

	struct Layer
	{
		const char* icon;
		const char* title;
		const char* description;
		bool* enabled;
		const char* detail;
	};
	const char* treeMode = settings.TreeModels == 0 ? T(TKEY("layer_trees_billboards"), "Billboards") : T(TKEY("layer_trees_3d"), "3D trees");
	const std::array<Layer, 6> layers{ {
		{ ICON_TI_MOUNTAIN, T(TKEY("terrain"), "Terrain"), T(TKEY("terrain_blurb"), "Distant landscape and water, as xLODGen."), &settings.Terrain, nullptr },
		{ ICON_TI_BUILDING_CASTLE, T(TKEY("objects"), "Objects"), T(TKEY("objects_blurb"), "Buildings, rocks and bridges, as DynDOLOD's object LOD."), &settings.Objects,
			settings.GlowingWindows ? T(TKEY("layer_objects_windows"), "Windows") : nullptr },
		{ ICON_TI_TREES, T(TKEY("trees"), "Trees"), T(TKEY("trees_blurb"), "Distant forests, as DynDOLOD's tree LOD."), &settings.Trees, treeMode },
		{ ICON_TI_PLANT_2, T(TKEY("grass"), "Grass"), T(TKEY("grass_blurb"), "Distant grass from a No Grass In Objects cache."), &settings.Grass, nullptr },
		{ ICON_TI_WINDMILL, T(TKEY("dynamic_lod"), "Dynamic LOD"), T(TKEY("dynamic_blurb"), "Windmills, lit windows and moving water far away."), &settings.DynamicLOD,
			GetModuleHandleW(L"DynDOLOD.dll") ? nullptr : T(TKEY("layer_dynamic_needs"), "Needs DynDOLOD NG") },
		{ ICON_TI_EYE_OFF, T(TKEY("occlusion"), "Occlusion"), T(TKEY("occlusion_blurb"), "Skips LOD that hills hide, for more FPS."), &settings.Occlusion, nullptr },
	} };

	std::array<Util::OptionCardContent, 3> row{};
	for (int r = 0; r < 2; ++r) {
		for (int c = 0; c < 3; ++c) {
			const auto& layer = layers[r * 3 + c];
			auto& card = row[c];
			card = { .icon = layer.icon,
				.title = layer.title,
				.status = *layer.enabled ? on : off,
				.statusColor = *layer.enabled ? palette.SuccessColor : palette.Disable,
				.status2 = *layer.enabled ? layer.detail : nullptr,
				.status2Color = palette.InfoColor,
				.cornerIcon = ICON_TI_POWER,
				.cornerTooltip = toggle,
				.cornerActive = *layer.enabled,
				.description = layer.description,
				.unavailable = !*layer.enabled };
		}
		Util::OptionCardClick click;
		const int selected = selectedLayer / 3 == r ? selectedLayer % 3 : -1;
		if (const int clicked = CardRow(r == 0 ? "##RuntimeLODLayers0" : "##RuntimeLODLayers1", row, selected, click); clicked >= 0) {
			selectedLayer = r * 3 + clicked;
			if (click == Util::OptionCardClick::Action)
				*layers[selectedLayer].enabled = !*layers[selectedLayer].enabled;
		}
	}

	const auto& layer = layers[std::clamp(selectedLayer, 0, 5)];
	ImGui::Spacing();
	IconText(layer.icon, ImGui::GetStyleColorVec4(ImGuiCol_Text), layer.title);
	ImGui::Separator();
	ImGui::BeginDisabled(!*layer.enabled);
	switch (selectedLayer) {
	case 0:
		DrawTerrain();
		break;
	case 1:
		DrawObjects();
		break;
	case 2:
		DrawTrees();
		break;
	case 3:
		DrawGrass();
		break;
	case 4:
		DrawDynamic();
		break;
	default:
		DrawOcclusion();
		break;
	}
	ImGui::EndDisabled();
}

void RuntimeDynamicLOD::DrawTerrain()
{
	Util::SettingColumns columns("##RuntimeLODTerrain", 2, 16.0f);
	Option(T(TKEY("stochastic"), "Blend Terrain Textures"), settings.StochasticTerrain, T(TKEY("stochastic_hint"), "Hides repeating ground tiles in the distance."),
		T(TKEY("stochastic_tooltip"), "Bakes landscape textures with stochastic tiling and blending, so distant ground doesn't show repeating tiles."));
	columns.Next();
	SliderFloat(T(TKEY("terrain_brightness"), "Terrain Brightness"), settings.TerrainBrightness, 0.5f, 4.0f, "%.2f",
		T(TKEY("terrain_brightness_tooltip"), "How much brighter terrain LOD textures are baked than the landscape textures, which the game's shaders light up.\nRaise it if distant ground looks darker than near ground. Default 2.15."));
	SliderFloat(T(TKEY("underwater_depth"), "Lower Terrain Under Water"), settings.UnderwaterDepth, 0.0f, 512.0f, "%.0f",
		T(TKEY("underwater_depth_tooltip"), "How far terrain under water is lowered, in game units, so it doesn't poke through distant water.\nDefault 64."));
}

void RuntimeDynamicLOD::DrawObjects()
{
	{
		Util::SettingColumns columns("##RuntimeLODObjects", 2, 16.0f);
		Option(T(TKEY("glowing_windows"), "Glowing Windows"), settings.GlowingWindows, T(TKEY("glowing_windows_hint"), "Distant windows light up at night."),
			T(TKEY("glowing_windows_tooltip"), "Distant windows that light up at night, as DynDOLOD's Glow windows.\nNeeds the window LOD models of DynDOLOD Resources SE."));
		Option(T(TKEY("simplify_missing"), "Simplify Models Without LOD"), settings.SimplifyMissing, T(TKEY("simplify_missing_hint"), "Gives LOD to objects whose mods have none."),
			T(TKEY("simplify_missing_tooltip"), "Objects flagged for LOD that have no LOD model get one simplified from their full model.\nTurn off to leave such objects out."));
		columns.Next();
		Option(T(TKEY("remove_hidden_faces"), "Remove Faces Under the Terrain"), settings.RemoveHiddenFaces, T(TKEY("remove_hidden_faces_hint"), "Smaller LOD that's faster to draw."),
			T(TKEY("remove_hidden_faces_tooltip"), "Leaves out the parts of LOD models buried in the landscape, so LOD is smaller and faster to draw."));
		Option(T(TKEY("prefer_plugin_lod"), "Prefer Plugins' LOD Models"), settings.PreferPluginLOD, T(TKEY("prefer_plugin_lod_hint"), "Off lets LOD model mods win, as in DynDOLOD."),
			T(TKEY("prefer_plugin_lod_tooltip"), "Uses the LOD models a plugin's records name over those found by file name in meshes\\lod.\nDynDOLOD's Prefer base record LOD assignments over rules; it notes worse visuals."));
	}
	Choice(T(TKEY("transparent_edges"), "Transparent Edges"), settings.TransparentEdges,
		{ T(TKEY("transparent_edges_off"), "As They Are"), T(TKEY("transparent_edges_create"), "Fill When Missing"), T(TKEY("transparent_edges_force"), "Always Fill") },
		T(TKEY("transparent_edges_tooltip"),
			"Colour of the see-through pixels around leaves, fences and other cut-out textures, which mipmaps blend in at a distance.\n"
			"As They Are: unchanged. Fill When Missing: the texture's average colour where it has none.\n"
			"Always Fill: the average colour everywhere. Filling stops dark or white outlines."));
}

void RuntimeDynamicLOD::DrawTrees()
{
	{
		Util::SettingColumns columns("##RuntimeLODTrees", 2, 16.0f);
		Choice(T(TKEY("tree_models"), "3D Tree LOD"), settings.TreeModels,
			{ T(TKEY("tree_models_off"), "Off"), T(TKEY("tree_models_missing"), "Make Missing"), T(TKEY("tree_models_all"), "Make All") },
			T(TKEY("tree_models_tooltip"),
				"Simplified 3D models for distant trees instead of billboards, as DynDOLOD's Ultra trees.\n"
				"Make Missing: for trees without a shipped 3D LOD model. Make All: replaces shipped ones too.\n"
				"Looks better from above and at an angle; uses more VRAM and GPU time than billboards."));
		Choice(T(TKEY("tree_billboards"), "Tree Billboards"), settings.TreeBillboards,
			{ T(TKEY("tree_billboards_missing"), "Render Missing"), T(TKEY("tree_billboards_always"), "Render All"), T(TKEY("tree_billboards_never"), "Never Render") },
			T(TKEY("tree_billboards_tooltip"),
				"Billboards are the flat pictures of trees in the distance, as TexGen renders them.\n"
				"Render Missing: only for trees whose mod has none. Render All: also replaces shipped ones, so all match your tree mods.\n"
				"Never Render: trees without a billboard get no LOD."));
		columns.Next();
		SliderFloat(T(TKEY("crown_brightness"), "Crown Brightness"), settings.TreeCrownBrightness, 0.1f, 3.0f, "%.2f",
			T(TKEY("crown_brightness_tooltip"), "Brightness of the leaves of tree LOD. Lower it if distant forests look lighter than near ones."));
		SliderFloat(T(TKEY("trunk_brightness"), "Trunk Brightness"), settings.TreeTrunkBrightness, 0.1f, 3.0f, "%.2f",
			T(TKEY("trunk_brightness_tooltip"), "Brightness of the trunks and branches of tree LOD."));
	}
	ImGui::BeginDisabled(!settings.Objects || !settings.DynamicLOD);
	Option(T(TKEY("large_trees"), "Full Trees in the Distance"), settings.LargeTrees,
		T(TKEY("large_trees_hint"), "Big trees keep their full model further out; costs performance."),
		T(TKEY("large_trees_tooltip"),
			"Makes big trees large references, so their full models show as far as uLargeRefLODGridSize reaches,\n"
			"as DynDOLOD's Large tree option. Needs Objects and Dynamic LOD. Many more full trees are drawn."));
	ImGui::BeginDisabled(!settings.LargeTrees);
	SliderFloat(T(TKEY("large_tree_size"), "Full Tree Size"), settings.LargeTreeSize, 100.0f, 2000.0f, "%.0f",
		T(TKEY("large_tree_size_tooltip"), "Trees at least this large (radius, game units) keep their full model.\nLower shows more full trees and costs more. DynDOLOD's TreeLargeRefSize, default 400."));
	ImGui::EndDisabled();
	ImGui::EndDisabled();
}

void RuntimeDynamicLOD::DrawGrass()
{
	Util::SettingHint(T(TKEY("grass_requirement"), "Needs a grass cache made with No Grass In Objects; without one there's nothing to make."), false);
	Util::SettingColumns columns("##RuntimeLODGrass", 2, 16.0f);
	SliderFloat(T(TKEY("grass_density"), "Grass Density"), settings.GrassDensity, 1.0f, 100.0f, "%.0f%%",
		T(TKEY("grass_density_tooltip"), "The share of cached grass that gets a distant billboard. Higher looks fuller and costs memory and GPU time.\nDynDOLOD suggests 50 or less with HD grass billboards, 33 or less for very dense grass. Default 20."));
	columns.Next();
	Choice(T(TKEY("grass_mode"), "Grass LOD Starts At"), settings.GrassMode, { T(TKEY("grass_mode_1"), "Loaded Cells"), T(TKEY("grass_mode_2"), "Large Reference Grid") },
		T(TKEY("grass_mode_tooltip"),
			"Where grass LOD takes over from real grass.\n"
			"Loaded Cells: at the edge of the loaded cells (DynDOLOD's Mode 1), better performance.\n"
			"Large Reference Grid: further out (Mode 2), better visuals.\n"
			"Must match DynDOLODGrassMode in No Grass In Objects' settings."));
}

void RuntimeDynamicLOD::DrawDynamic()
{
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	if (GetModuleHandleW(L"DynDOLOD.dll"))
		IconText(ICON_TI_CIRCLE_CHECK, palette.SuccessColor, T(TKEY("dyndolod_runtime_found"), "DynDOLOD NG's runtime is installed."));
	else
		IconText(ICON_TI_ALERT_TRIANGLE, palette.Warning, T(TKEY("dyndolod_runtime_missing"), "DynDOLOD NG's runtime isn't installed: only static LOD is made."));
	Util::SettingHint(T(TKEY("dynamic_requirements"),
						  "Needs DynDOLOD DLL NG with its scripts and DynDOLOD Resources SE, at the versions CS-LOD was made for. "
						  "Saves made with dynamic LOD need its plugins: keep it on for that playthrough."),
		false);
	ImGui::Spacing();
	{
		Util::SettingColumns columns("##RuntimeLODDynamic", 2, 16.0f);
		Option(T(TKEY("fake_lights"), "Fake Lights"), settings.FakeLights, T(TKEY("fake_lights_hint"), "A glow at distant light sources."),
			T(TKEY("fake_lights_tooltip"), "A soft glow at distant light sources that reach far, such as city lights at night.\nUses the glow models of DynDOLOD Resources SE."));
		columns.Next();
		Util::FitNextItemWithLabel(T(TKEY("near_grid"), "Near Grid"));
		if (ImGui::SliderInt(T(TKEY("near_grid"), "Near Grid"), &settings.NearGrid, 5, 31, "%d", ImGuiSliderFlags_AlwaysClamp))
			settings.NearGrid |= 1;
		Tooltip(T(TKEY("near_grid_tooltip"), "Cells across, around the player, where dynamic LOD shows its nearer models. Odd numbers only.\nDynDOLOD's NearGridsToLoad, default 11."));
		Util::FitNextItemWithLabel(T(TKEY("far_grid"), "Far Grid"));
		if (ImGui::SliderInt(T(TKEY("far_grid"), "Far Grid"), &settings.FarGrid, 5, 61, "%d", ImGuiSliderFlags_AlwaysClamp))
			settings.FarGrid |= 1;
		settings.FarGrid = std::max(settings.FarGrid, settings.NearGrid);
		Tooltip(T(TKEY("far_grid_tooltip"), "Cells across where dynamic LOD shows at all. At least the near grid; larger costs far more than it looks.\nDynDOLOD's FarGridsToLoad, default 21."));
	}
}

void RuntimeDynamicLOD::DrawOcclusion()
{
	Util::SettingHint(T(TKEY("occlusion_hint"), "Tells the game which distant LOD each cell can't see, so it isn't drawn. Makes the first run longer."), false);
	Choice(T(TKEY("occlusion_quality"), "Occlusion Quality"), settings.OcclusionQuality,
		{ T(TKEY("occlusion_quality_1"), "Low"), T(TKEY("occlusion_quality_2"), "Medium"), T(TKEY("occlusion_quality_3"), "High") },
		T(TKEY("occlusion_quality_tooltip"),
			"How many viewpoints in each cell are tested: Low its centre, Medium centre and corners, High sixteen.\n"
			"Medium is DynDOLOD's default; High compares far more samples, hides more LOD and can make the run many times longer."));
}

void RuntimeDynamicLOD::DrawGeneral()
{
	Util::SectionCard card("##RuntimeLODGeneral", ICON_TI_WORLD, T(TKEY("general_card"), "Quality and Worldspaces"));
	{
		Util::SettingColumns columns("##RuntimeLODGeneralColumns", 2, 16.0f);
		Choice(T(TKEY("quality"), "LOD Quality"), settings.Quality,
			{ T(TKEY("quality_low"), "Low"), T(TKEY("quality_medium"), "Medium"), T(TKEY("quality_high"), "High"), T(TKEY("quality_ultra"), "Ultra") },
			T(TKEY("quality_tooltip"),
				"Texture sizes and mesh detail of the LOD.\n"
				"Low: smallest files, least VRAM, blurrier distance.\n"
				"Medium: the defaults; suits 1080p and 1440p, as DynDOLOD's 1024 max LOD tile size.\n"
				"High: more terrain detail, sharper tree billboards and a sharper world map (LOD32), as Dragonborn's Fate's LOD guide.\n"
				"Ultra: the sharpest, for 4K (2048 tiles); more VRAM, disk space and a longer first run."));
		Util::FitNextItemWithLabel(T(TKEY("threads"), "Threads"));
		ImGui::SliderInt(T(TKEY("threads"), "Threads"), &settings.Threads, 0, static_cast<int>(std::max(1u, std::thread::hardware_concurrency())), "%d", ImGuiSliderFlags_AlwaysClamp);
		Tooltip(T(TKEY("threads_tooltip"), "CPU threads the LOD run uses. 0 uses every core, which is fastest.\nLower it to keep the PC responsive while it runs."));
		columns.Next();
		Util::FitNextItemWithLabel(T(TKEY("worldspaces"), "Worldspaces"));
		ImGui::InputTextWithHint(T(TKEY("worldspaces"), "Worldspaces"), T(TKEY("worldspaces_all"), "All with LOD"), &settings.Worldspaces);
		Tooltip(T(TKEY("worldspaces_tooltip"),
			"EditorIDs of the worldspaces that get LOD, separated by commas, such as Tamriel, DLC2SolstheimWorld.\n"
			"Empty for every worldspace that has LOD settings; fewer makes the first run shorter."));
	}

	ImGui::Spacing();
	ImGui::TextUnformatted(T(TKEY("seasons"), "Seasons"));
	Tooltip(T(TKEY("seasons_tooltip"), "Extra object and tree LOD for Seasons of Skyrim, which a seasons mod switches to.\nOnly tick the seasons your mods have; each adds to the run and to disk space."));
	Util::SettingColumns seasons("##RuntimeLODSeasons", 4, 7.0f);
	Checkbox(T(TKEY("season_winter"), "Winter"), settings.SeasonWinter, T(TKEY("season_winter_tooltip"), "Snow-covered LOD for winter (WIN)."));
	seasons.Next();
	Checkbox(T(TKEY("season_spring"), "Spring"), settings.SeasonSpring, T(TKEY("season_spring_tooltip"), "LOD for spring (SPR)."));
	seasons.Next();
	Checkbox(T(TKEY("season_summer"), "Summer"), settings.SeasonSummer, T(TKEY("season_summer_tooltip"), "LOD for summer (SUM)."));
	seasons.Next();
	Checkbox(T(TKEY("season_autumn"), "Autumn"), settings.SeasonAutumn, T(TKEY("season_autumn_tooltip"), "LOD for autumn (AUT)."));
}

void RuntimeDynamicLOD::DrawOtherLODTools()
{
	Util::SectionCard card("##RuntimeLODOtherTools", ICON_TI_STACK_3, T(TKEY("other_tools"), "DynDOLOD and Other LOD Tools"));
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	const auto item = [&](const char* a_icon, const char* a_title, const char* a_text) {
		IconText(a_icon, palette.InfoColor, a_title);
		Util::SettingHint(a_text, false);
		ImGui::Spacing();
	};
	item(ICON_TI_ALERT_TRIANGLE, T(TKEY("other_tools_output"), "DynDOLOD or Oculory output"),
		T(TKEY("other_tools_output_text"),
			"While DynDOLOD.esm, DynDOLOD.esp or Oculory LOD.esp made by them is active, nothing is made here and their LOD is used. "
			"To use this feature instead, disable their output mod; to keep theirs, turn off Make LOD When the Game Starts. "
			"Dynamic LOD made here writes its own DynDOLOD.esm and DynDOLOD.esp, which DynDOLOD NG's runtime reads."));
	item(ICON_TI_WINDMILL, T(TKEY("other_tools_runtime"), "DynDOLOD DLL NG and DynDOLOD Resources SE"),
		T(TKEY("other_tools_runtime_text"),
			"Not output: keep them installed. Static LOD needs neither. Dynamic LOD needs both, at the versions CS-LOD was made for; "
			"glowing windows and fake lights use Resources' models."));
	item(ICON_TI_MOUNTAIN, T(TKEY("other_tools_xlodgen"), "xLODGen and LOD texture mods"),
		T(TKEY("other_tools_xlodgen_text"), "Terrain and object LOD made here replace theirs where both exist. Turn off Terrain or Objects to keep theirs."));
}

void RuntimeDynamicLOD::DrawOutput()
{
	Util::SectionCard card("##RuntimeLODOutput", ICON_TI_FOLDER_OPEN, T(TKEY("output"), "Where LOD Goes"));
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	Option(T(TKEY("output_to_mod"), "Save LOD as a Mod"), settings.OutputToMod,
		T(TKEY("output_to_mod_hint"), "A mod of its own in MO2's mods folder, instead of overwrite or Data."),
		T(TKEY("output_to_mod_tooltip"),
			"Writes the LOD into a mod folder of its own, which your mod manager lists like any other mod.\n"
			"Off writes into Data: MO2 puts it in overwrite, Vortex and manual installs in the game's Data folder.\n"
			"The mod only shows in the game while it's active, and MO2 picks up a new mod at its next launch:\n"
			"the first time, the LOD is made, then you activate the mod in MO2 and start the game again."));
	if (!settings.OutputToMod)
		return;

	const auto& found = FindModsFolder();
	{
		Util::SettingColumns columns("##RuntimeLODOutputColumns", 2, 16.0f);
		Util::FitNextItemWithLabel(T(TKEY("output_mod"), "Mod Name"));
		ImGui::InputText(T(TKEY("output_mod"), "Mod Name"), &settings.OutputMod);
		Tooltip(T(TKEY("output_mod_tooltip"), "The mod's folder name, as your mod manager lists it."));
		columns.Next();
		const auto hint = found ? found->u8string() : std::u8string(u8"");
		Util::FitNextItemWithLabel(T(TKEY("mods_folder"), "Mods Folder"));
		ImGui::InputTextWithHint(T(TKEY("mods_folder"), "Mods Folder"), found ? reinterpret_cast<const char*>(hint.c_str()) : T(TKEY("mods_folder_none"), "Not found: choose one"), &settings.ModsFolder);
		Tooltip(T(TKEY("mods_folder_tooltip"), "Your mod manager's mods folder. Empty for the one Community Shaders is installed in, which MO2's is found as."));
		if (Util::LabeledButton("##RuntimeLODChooseMods", Icons::TI(ICON_TI_FOLDER_OPEN), T(TKEY("mods_folder_choose"), "Choose"))) {
			std::array<wchar_t, MAX_PATH> buffer{};
			const auto title = stl::utf8_to_utf16(T(TKEY("mods_folder_title"), "Choose your mod manager's mods folder")).value_or(L"");
			BROWSEINFOW dialog{ .hwndOwner = GetActiveWindow(), .pszDisplayName = buffer.data(), .lpszTitle = title.c_str(), .ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE };
			if (const auto item = SHBrowseForFolderW(&dialog)) {
				if (SHGetPathFromIDListW(item, buffer.data()))
					settings.ModsFolder = reinterpret_cast<const char*>(std::filesystem::path(buffer.data()).u8string().c_str());
				CoTaskMemFree(item);
			}
		}
	}
	try {
		const auto folder = OutputFolder(settings);
		ImGui::TextUnformatted(T(TKEY("output_folder"), "LOD goes into:"));
		ImGui::SameLine();
		ImGui::TextColored(palette.InfoColor, "%s", reinterpret_cast<const char*>(folder.u8string().c_str()));
	} catch (const std::exception& error) {
		ImGui::TextColored(palette.Warning, "%s", error.what());
	}
	Util::SettingHint(T(TKEY("output_steps"),
						  "After the LOD is made the first time: activate the mod in MO2's left pane, then start the game again. "
						  "Remove old LOD from MO2's overwrite folder (meshes, textures, CS-LOD.esp, oculory-lod.json), or it wins over the mod."),
		false);
}

void RuntimeDynamicLOD::DrawSettings()
{
	DrawStatusCard();

	{
		Util::DisableGuard disabled(!settings.MakeLOD);
		{
			Util::SectionCard card("##RuntimeLODPresetsCard", ICON_TI_SPARKLES, T(TKEY("presets"), "Presets"));
			DrawPresets();
		}
		{
			Util::SectionCard card("##RuntimeLODLayersCard", ICON_TI_STACK_3, T(TKEY("layers"), "What to Make"));
			Util::SettingHint(T(TKEY("layers_hint"), "Pick a layer to see its options; the power button turns it on or off."), false);
			DrawLayers();
		}
		DrawGeneral();
		DrawOutput();
	}

	DrawOtherLODTools();

	Util::SectionCard card("##RuntimeLODEngine", ICON_TI_TOOLS, T(TKEY("engine"), "Engine"));
	Option(T(TKEY("fix_large_references"), "Fix Large References"), settings.FixLargeReferences,
		T(TKEY("fix_large_references_hint"), "Stops LOD showing on top of full models. Works with any LOD."),
		T(TKEY("fix_large_references_tooltip"),
			"Hides the LOD of large references once their full models are there, also in cells with deleted, disabled or overridden ones,\n"
			"where the game leaves it visible and it flickers. Works with any LOD, including DynDOLOD's."));
}

#undef I18N_KEY_PREFIX
