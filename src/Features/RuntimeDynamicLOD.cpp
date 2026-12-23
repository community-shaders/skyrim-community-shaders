#include "RuntimeDynamicLOD.h"

#include "ExtendedMaterials.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "LinearLighting.h"
#include "Menu.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "RuntimeDynamicLOD/BlockCulling.h"
#include "RuntimeDynamicLOD/LargeReferenceFix.h"
#include "RuntimeDynamicLOD/TerrainLOD4.h"
#include "State.h"
#include "Utils/DebugSection.h"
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
	SeasonWinter,
	SeasonSpring,
	SeasonSummer,
	SeasonAutumn,
	StochasticTerrain,
	TerrainBrightness,
	UnderwaterDepth,
	TerrainBias,
	TerrainDiffuseSize,
	TerrainNormalSize,
	TerrainMeshError,
	TerrainSkirt,
	ProtectCellBorders,
	TerrainVertexColors,
	TerrainFormat,
	SkipHidden,
	ObjectAtlasSize,
	BillboardSize,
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
		RESTART_FIELD(SeasonWinter, "Winter"),
		RESTART_FIELD(SeasonSpring, "Spring"),
		RESTART_FIELD(SeasonSummer, "Summer"),
		RESTART_FIELD(SeasonAutumn, "Autumn"),
		RESTART_FIELD(StochasticTerrain, "Blend Terrain Textures"),
		RESTART_FIELD(TerrainBrightness, "Terrain Brightness"),
		RESTART_FIELD(UnderwaterDepth, "Lower Terrain Under Water"),
		RESTART_FIELD(TerrainBias, "Terrain Offset"),
		RESTART_FIELD(TerrainDiffuseSize, "Terrain Diffuse Size"),
		RESTART_FIELD(TerrainNormalSize, "Terrain Normal Size"),
		RESTART_FIELD(TerrainMeshError, "Terrain Mesh Error"),
		RESTART_FIELD(TerrainSkirt, "Terrain Skirt"),
		RESTART_FIELD(ProtectCellBorders, "Protect Cell Borders"),
		RESTART_FIELD(TerrainVertexColors, "Vertex Colours"),
		RESTART_FIELD(TerrainFormat, "Texture Format"),
		RESTART_FIELD(ObjectAtlasSize, "Object Atlas Size"),
		RESTART_FIELD(BillboardSize, "Billboard Size"),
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

	constexpr std::array kTextureFormats{ "bc7", "bc3", "bc1", "rgba8" };

	/** @brief A texture size as a power of two the game reads, 32 to 4096. */
	int TextureSize(int a_size)
	{
		return static_cast<int>(std::bit_floor(static_cast<unsigned>(std::clamp(a_size, 32, 4096))));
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

	/** @brief A path as UTF-8 for the log; path::string() throws for what the system's code page can't hold. */
	std::string PathText(const std::filesystem::path& a_path)
	{
		const auto text = a_path.u8string();
		return { text.begin(), text.end() };
	}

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

	/** A quarter of the cores, at least one, stay free for the rest of the computer. */
	int AutoThreads()
	{
		const auto cores = static_cast<int>(std::thread::hardware_concurrency());
		return std::max(1, cores - std::max(1, cores / 4));
	}

	/** @param a_lod4Chosen Whether TerrainLOD4 picks between the load order's LOD4 terrain and the generated one in game. */
	std::string MakeRequest(const Settings& a_settings, bool a_lod4Chosen)
	{
		json request;
		auto& terrain = request["terrain"];
		terrain["enabled"] = a_settings.Terrain;
		terrain["lod4Apart"] = a_lod4Chosen;
		terrain["heightMap"] = true;
		// Nothing would keep it from replacing the LOD4 that Extended Materials draws on.
		if (!a_lod4Chosen && globals::features::extendedMaterials.loaded)
			terrain["levels"] = { 8, 16, 32 };
		std::array<int, 4> diffuse{}, normal{};
		std::ranges::transform(a_settings.TerrainDiffuseSize, diffuse.begin(), TextureSize);
		std::ranges::transform(a_settings.TerrainNormalSize, normal.begin(), TextureSize);
		terrain["diffuseSize"] = diffuse;
		terrain["normalSize"] = normal;
		std::array<float, 4> error{};
		std::ranges::transform(a_settings.TerrainMeshError, error.begin(), [](float a_error) { return std::clamp(a_error, 1.0f, 2048.0f); });
		terrain["maxError"] = error;
		terrain["skirt"] = std::clamp(a_settings.TerrainSkirt, 0.0f, 1024.0f);
		terrain["protectCellBorders"] = a_settings.ProtectCellBorders;
		terrain["vertexColors"] = a_settings.TerrainVertexColors;
		terrain["diffuseBias"] = std::clamp(a_settings.TerrainBias, -0.5f, 0.5f);
		request["textureFormat"] = Pick(kTextureFormats, a_settings.TerrainFormat);
		terrain["stochastic"] = a_settings.StochasticTerrain;
		terrain["diffuseGain"] = std::clamp(a_settings.TerrainBrightness, 0.5f, 4.0f);
		terrain["waterDelta"] = std::clamp(a_settings.UnderwaterDepth, 0.0f, 512.0f);

		auto& objects = request["objects"];
		objects["enabled"] = a_settings.Objects;
		objects["lodTileSize"] = TextureSize(a_settings.ObjectAtlasSize);
		// A dense forest's LOD4 block has over a million triangles; nine in ten blocks have less than about this.
		objects["blockTriangles"] = 250000;
		// About a pixel at 1440p where the game's Ultra settings start each level: 35,000 and 70,000 units away.
		objects["maxError"] = { 0.0f, 24.0f, 48.0f, 96.0f };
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
		trees["billboardSize"] = TextureSize(a_settings.BillboardSize);
		trees["billboards"] = Pick(kTreeBillboards, a_settings.TreeBillboards);
		trees["models"] = Pick(kTreeModels, a_settings.TreeModels);
		// A dense forest's LOD4 block is around 100 MB at the generator's default of 2000, and a third of that at 500.
		trees["modelTriangles"] = 500;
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
		request["threads"] = a_settings.Threads > 0 ? a_settings.Threads : AutoThreads();

		// Objects keep True PBR, on the atlas and off it (TruePBR precompiles the LOD object permutations); a billboard is baked
		// to the legacy diffuse that shows the same colour under the lighting CS draws with now, Linear Lighting's or the
		// gamma pipeline's.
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
			logger::info("[Runtime Dynamic LOD] Using {}", PathText(path));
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

	std::string ReadAll(const std::filesystem::path& a_path)
	{
		std::ifstream file(a_path, std::ios::binary);
		return { std::istreambuf_iterator<char>(file), {} };
	}

	/** @brief A mesh and a texture of each worldspace's LOD in a_folder, by their paths in it. */
	std::vector<std::filesystem::path> SampleFiles(const std::filesystem::path& a_folder)
	{
		std::vector<std::filesystem::path> files;
		std::error_code error;
		for (const auto* kind : { "meshes", "textures" }) {
			for (const auto& world : std::filesystem::directory_iterator(a_folder / kind / "terrain", error)) {
				for (const auto& file : std::filesystem::directory_iterator(world.path(), error)) {
					if (!file.is_regular_file(error))
						continue;
					files.push_back(file.path().lexically_relative(a_folder));
					break;
				}
			}
		}
		return files;
	}

	/** @brief Makes the output mod's folder, with a meta.ini so that MO2 lists it as a mod. Throws when it's another mod's. */
	void MakeModFolder(const std::filesystem::path& a_folder)
	{
		std::filesystem::create_directories(a_folder);
		// CS-LOD starts its journal before its first file, and lists the files once done.
		const bool ours = std::filesystem::exists(a_folder / "oculory-lod.json") || std::filesystem::exists(a_folder / "oculory-lod.journal") ||
		                  ReadAll(a_folder / "meta.ini").contains("Runtime Dynamic LOD");
		if (!ours && std::ranges::any_of(std::filesystem::directory_iterator(a_folder), [](const auto& a_entry) { return a_entry.path().filename() != "meta.ini"; }))
			throw std::runtime_error("the output mod's folder has another mod's files; choose another mod name");
		if (std::filesystem::exists(a_folder / "meta.ini"))
			return;
		std::ofstream meta(a_folder / "meta.ini", std::ios::binary);
		meta << "[General]\r\nmodid=0\r\nversion=\r\ncomments=Made by Community Shaders' Runtime Dynamic LOD\r\n";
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

const void* RuntimeDynamicLOD::GetBootValue(std::string_view a_jsonKey) const
{
	const auto field = std::ranges::find_if(kRestartFields, [&](const auto& a_field) { return a_field.jsonKey == a_jsonKey; });
	if (!bootSettings || field == kRestartFields.end())
		return nullptr;
	// Callers compare the bytes, which differ between equal strings: those are answered with the live one.
	const auto* live = reinterpret_cast<const std::byte*>(&settings) + field->offset;
	for (const auto text : { &Settings::Worldspaces, &Settings::OutputMod, &Settings::ModsFolder })
		if (live == reinterpret_cast<const std::byte*>(&(settings.*text)) && settings.*text == (*bootSettings).*text)
			return live;
	return reinterpret_cast<const std::byte*>(&*bootSettings) + field->offset;
}

void RuntimeDynamicLOD::PostPostLoad()
{
	bootSettings = settings;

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

	lod4Chosen = TerrainLOD4::Install();
	if (!lod4Chosen)
		logger::warn("[Runtime Dynamic LOD] LOD4 terrain isn't chosen in game: unexpected code (another mod or an unverified runtime)");

	if (settings.MakeLOD)
		MakeLOD();
}

bool RuntimeDynamicLOD::ShouldSkipRenderPass(const RE::BSRenderPass* a_pass)
{
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	if (!globals::state->inWorld || !settings.SkipHidden || !a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return false;
	const auto& flags = a_pass->shaderProperty->flags;
	const bool terrain = flags.any(Flag::kLODLandscape);
	return (terrain || flags.any(Flag::kLODObjects, Flag::kHDLODObjects)) && BlockCulling::Hidden(*a_pass->geometry, terrain);
}

void RuntimeDynamicLOD::CaptureOccluders()
{
	if (settings.SkipHidden)
		BlockCulling::Capture();
}

void RuntimeDynamicLOD::ClearShaderCache()
{
	BlockCulling::ClearShaderCache();
}

void RuntimeDynamicLOD::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	const auto [tested, skipped] = BlockCulling::Counts();
	ImGui::Text(T(TKEY("debug_hidden"), "LOD draws: %u, skipped as hidden: %u"), tested, skipped);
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
			logger::info("[Runtime Dynamic LOD] LOD goes into {}", PathText(paths.output));
		}
		const cslod::ingame::Options options{ .settings = MakeRequest(settings, lod4Chosen), .dynamic = settings.DynamicLOD };
		cslod::ingame::ProgressWindow window(LogLine, { .title = L"Community Shaders Dynamic LOD",
														  .message = Wide(T(TKEY("window_message"), "Building LOD for your load order. Skyrim will start when it's done.")),
														  .skip = Wide(T(TKEY("window_skip"), "Skip This Time")),
														  .stopping = Wide(T(TKEY("window_stopping"), "Stopping...")) });
		cslod::ingame::Prepared prepared;
		window.Run([&] { prepared = cslod::ingame::Prepare(paths, options, window); });

		status.outcome = !prepared.other.empty() ? Outcome::OtherLOD : prepared.made ? Outcome::Made :
		                                                                               Outcome::UpToDate;
		status.detail = prepared.other;
		status.problem = prepared.problem;
		// The last run's plugins still load below: saves need their records.
		if (prepared.stopped) {
			status.outcome = Outcome::Stopped;
			status.detail = std::exchange(status.problem, {});
		}
		// The other program's LOD is the one shown, so no plugins of ours load.
		if (status.outcome == Outcome::OtherLOD)
			return;
		if (!paths.output.empty()) {
			// The virtual file system shows a mod folder in Data only when it's active at launch.
			const auto list = ReadAll(paths.output / "oculory-lod.json");
			const auto seen = ReadAll(paths.data / "oculory-lod.json");
			status.hidden = !list.empty() && seen.empty();
			// A plugin or file of the same name from elsewhere, such as an older run's in the overwrite, isn't this LOD's.
			const auto isOurs = [&](const std::filesystem::path& a_file) {
				std::error_code error;
				return std::filesystem::equivalent(paths.data / a_file, paths.output / a_file, error);
			};
			status.shadowed = !list.empty() && !seen.empty() && (seen != list || !std::ranges::all_of(SampleFiles(paths.output), isOurs));
			if (status.hidden)
				logger::warn("[Runtime Dynamic LOD] {} isn't in Data: activate it in the mod manager and restart", PathText(paths.output.filename()));
			if (status.shadowed)
				logger::warn("[Runtime Dynamic LOD] Other LOD in Data, such as in MO2's overwrite, wins over {}", PathText(paths.output.filename()));
			if (status.hidden || !std::ranges::all_of(prepared.plugins, isOurs)) {
				logger::warn("[Runtime Dynamic LOD] The LOD's plugins in Data aren't those in {}, so they aren't loaded last", PathText(paths.output.filename()));
				return;
			}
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

	/** @brief Whether DynDOLOD NG's runtime, which shows dynamic LOD, is installed. */
	bool HasDynDOLOD()
	{
		return GetModuleHandleW(L"DynDOLOD.dll") != nullptr;
	}

	/** @brief A Tabler icon in the icon font. */
	void Icon(const char* a_icon, const ImVec4& a_color)
	{
		Icons::FontGuard font(Icons::TI(a_icon));
		ImGui::TextColored(a_color, "%s", a_icon);
	}

	/** @brief An icon, then text on the same line, both in a_color. */
	void IconText(const char* a_icon, const ImVec4& a_color, const char* a_text)
	{
		Icon(a_icon, a_color);
		ImGui::SameLine();
		ImGui::TextColored(a_color, "%s", a_text);
	}

	/** @brief A combo over translated item names, the first of which is a_first; a_tooltip explains every choice. */
	void Choice(const char* a_label, int& a_value, std::initializer_list<const char*> a_items, const char* a_tooltip, int a_first = 0)
	{
		const std::vector<const char*> items(a_items);
		int index = std::clamp(a_value - a_first, 0, static_cast<int>(items.size()) - 1);
		Util::FitNextItemWithLabel(a_label);
		ImGui::Combo(a_label, &index, items.data(), static_cast<int>(items.size()));
		a_value = index + a_first;
		Tooltip(a_tooltip);
	}

	void SliderFloat(const char* a_label, float& a_value, float a_min, float a_max, const char* a_format, const char* a_tooltip)
	{
		Util::FitNextItemWithLabel(a_label);
		ImGui::SliderFloat(a_label, &a_value, a_min, a_max, a_format, ImGuiSliderFlags_AlwaysClamp);
		Tooltip(a_tooltip);
	}

	constexpr std::array kTextureSizes{ 64, 128, 256, 512, 1024, 2048, 4096 };
	constexpr std::array kTextureSizeNames{ "64", "128", "256", "512", "1024", "2048", "4096" };

	/** @brief A combo over power-of-two texture sizes; a_label may be "##id" for a table cell. */
	void SizeChoice(const char* a_label, int& a_value, const char* a_tooltip)
	{
		int index = static_cast<int>(std::ranges::find(kTextureSizes, TextureSize(a_value)) - kTextureSizes.begin());
		if (a_label[0] == '#')
			ImGui::SetNextItemWidth(-FLT_MIN);
		else
			Util::FitNextItemWithLabel(a_label);
		if (ImGui::Combo(a_label, &index, kTextureSizeNames.data(), static_cast<int>(kTextureSizeNames.size())))
			a_value = kTextureSizes[static_cast<std::size_t>(index)];
		Tooltip(a_tooltip);
	}

	/**
	 * @brief About how much disk a level's terrain textures take, in GB.
	 *
	 * shortcut: the block counts are those of the vanilla worldspaces with a large mod list's; count the load order's if
	 * the estimate has to be closer.
	 */
	float TerrainGigabytes(const Settings& a_settings, std::size_t a_level)
	{
		constexpr std::array<float, 4> kBlocks{ 3000, 510, 175, 75 };
		constexpr std::array<float, kTextureFormats.size()> kTexelBytes{ 1.0f, 1.0f, 0.5f, 4.0f };
		constexpr float kMips = 4.0f / 3.0f;
		const auto diffuse = static_cast<float>(TextureSize(a_settings.TerrainDiffuseSize[a_level])), normal = static_cast<float>(TextureSize(a_settings.TerrainNormalSize[a_level]));
		const auto format = static_cast<std::size_t>(std::clamp(a_settings.TerrainFormat, 0, static_cast<int>(kTexelBytes.size()) - 1));
		return kBlocks[a_level] * (diffuse * diffuse + normal * normal) * kTexelBytes[format] * kMips / (1024.0f * 1024.0f * 1024.0f);
	}

	/** @brief An odd-only grid size slider, as DynDOLOD's grids are. */
	void GridSlider(const char* a_label, int& a_value, int a_min, int a_max, const char* a_tooltip)
	{
		Util::FitNextItemWithLabel(a_label);
		if (ImGui::SliderInt(a_label, &a_value, a_min, a_max, "%d", ImGuiSliderFlags_AlwaysClamp))
			a_value |= 1;
		Tooltip(a_tooltip);
	}

	/**
	 * @brief A row of OptionCards of equal height.
	 * @return The index of the card clicked, or -1; o_click says whether its card or its corner button was.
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
	const char* text = T(TKEY("status_not_run"), "No LOD made this launch");
	switch (status.outcome) {
	case Outcome::Made:
		icon = ICON_TI_CIRCLE_CHECK;
		color = palette.SuccessColor;
		text = T(TKEY("status_made"), "LOD made this launch");
		break;
	case Outcome::UpToDate:
		icon = ICON_TI_CIRCLE_CHECK;
		color = palette.SuccessColor;
		text = T(TKEY("status_up_to_date"), "LOD is up to date");
		break;
	case Outcome::OtherLOD:
		icon = ICON_TI_ALERT_TRIANGLE;
		color = palette.Warning;
		text = T(TKEY("status_other"), "Skipped: another LOD plugin is active:");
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
		text = T(TKEY("status_vr"), "Skyrim VR isn't supported");
	}

	Util::SectionCard card("##RuntimeLODStatus", ICON_TI_MAP_2, T(TKEY("status_card"), "Runtime LOD"));
	IconText(icon, color, text);
	if (!status.detail.empty() && (status.outcome == Outcome::OtherLOD || status.outcome == Outcome::Stopped)) {
		ImGui::SameLine();
		ImGui::TextWrapped("%s", status.detail.c_str());
	}
	if (!status.plugins.empty()) {
		ImGui::SameLine();
		ImGui::TextColored(palette.Disable, "(%s)", pystring::join(", ", status.plugins).c_str());
	}
	if (!status.problem.empty())
		ImGui::TextColored(palette.Warning, "%s %s", T(TKEY("status_dynamic"), "No dynamic LOD:"), status.problem.c_str());
	if (status.hidden)
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_hidden"), "The LOD mod isn't in Data. Enable it in your mod manager and restart."));
	if (status.shadowed)
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_shadowed"), "Older LOD overrides the LOD mod. Remove it from MO2's overwrite folder."));
	if (status.largeReferences == false)
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("status_large_references"), "Large reference fix not installed: unknown game version, or another mod patches the same code."));

	Checkbox(T(TKEY("make_lod"), "Make LOD at Startup"), settings.MakeLOD,
		T(TKEY("make_lod_tooltip"),
			"Builds distant LOD for your load order before the game loads plugins.\n"
			"Only runs when the load order, its files or these settings change; otherwise the check takes under a second.\n"
			"Replaces running DynDOLOD, TexGen and xLODGen yourself."));
	ImGui::SameLine();
	{
		Util::DisableGuard disabled(remakeQueued || !settings.MakeLOD);
		if (Util::LabeledButton("##RuntimeLODRemake", Icons::TI(ICON_TI_REFRESH), T(TKEY("remake"), "Rebuild Next Launch"))) {
			try {
				const auto output = OutputFolder(settings);
				std::filesystem::remove(output.empty() ? StatePath() : output / StatePath().filename());
				remakeQueued = true;
			} catch (const std::exception& error) {
				logger::error("[Runtime Dynamic LOD] Can't queue a rebuild: {}", error.what());
			}
		}
	}
	Tooltip(T(TKEY("remake_tooltip"), "Rebuilds all LOD at the next start. Use it if distant LOD looks wrong after editing mods by hand."));
	ImGui::SameLine();
	ImGui::TextColored(palette.RestartNeeded, "%s", T(TKEY("restart"), "Changes apply on restart."));
}

namespace
{
	/** @brief CS-LOD's default height errors per terrain level, times a_scale. */
	std::array<float, 4> MeshError(float a_scale)
	{
		return { 64.0f * a_scale, 128.0f * a_scale, 256.0f * a_scale, 512.0f * a_scale };
	}
}

void RuntimeDynamicLOD::DrawPresets()
{
	struct Preset
	{
		std::array<int, 4> terrainTextures;
		float meshError;
		int objectAtlas, billboard;
		bool ultraTrees, extras, occlusion;
	};
	// Each sets what a typical DynDOLOD setup picks; worldspaces, seasons, grass and the engine fix stay the user's own.
	constexpr std::array<Preset, 3> kPresets{ {
		{ { 256, 128, 128, 64 }, 1.5f, 512, 128, false, false, true },
		{ { 512, 256, 256, 128 }, 1.0f, 1024, 256, false, false, false },
		{ { 512, 256, 256, 512 }, 0.75f, 1024, 512, true, true, true },  // Dragonborn's Fate's xLODGen terrain sizes
	} };
	const auto matches = [&](const Preset& a_preset) {
		return settings.TerrainDiffuseSize == a_preset.terrainTextures && settings.TerrainNormalSize == a_preset.terrainTextures &&
		       settings.TerrainMeshError == MeshError(a_preset.meshError) && settings.ObjectAtlasSize == a_preset.objectAtlas && settings.BillboardSize == a_preset.billboard &&
		       settings.Terrain && settings.Objects && settings.Trees && settings.DynamicLOD && (settings.TreeModels == 1) == a_preset.ultraTrees &&
		       settings.TreeBillboards == 0 && settings.GlowingWindows == a_preset.extras && settings.FakeLights == a_preset.extras && !settings.LargeTrees &&
		       settings.Occlusion == a_preset.occlusion && settings.OcclusionQuality == 2 && settings.NearGrid == 11 && settings.FarGrid == 21;
	};
	const auto apply = [&](const Preset& a_preset) {
		settings.TerrainDiffuseSize = settings.TerrainNormalSize = a_preset.terrainTextures;
		settings.TerrainMeshError = MeshError(a_preset.meshError);
		settings.ObjectAtlasSize = a_preset.objectAtlas;
		settings.BillboardSize = a_preset.billboard;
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

	const std::array<Util::Segment, 4> segments{ {
		{ .label = T(TKEY("preset_performance"), "Performance"), .icon = Icons::TI(ICON_TI_GAUGE), .tooltip = T(TKEY("preset_performance_tooltip"), "Small textures, billboard trees, occlusion. For under 6 GB of VRAM.") },
		{ .label = T(TKEY("preset_balanced"), "Balanced"), .icon = Icons::TI(ICON_TI_ADJUSTMENTS_HORIZONTAL), .tooltip = T(TKEY("preset_balanced_tooltip"), "The defaults and the quickest first run.") },
		{ .label = T(TKEY("preset_quality"), "Quality"), .icon = Icons::TI(ICON_TI_SPARKLES), .tooltip = T(TKEY("preset_quality_tooltip"), "Dragonborn's Fate's DynDOLOD setup: sharper terrain, 3D trees, glow, occlusion. 3D trees use more VRAM.") },
		{ .label = T(TKEY("preset_custom"), "Custom"), .icon = Icons::TI(ICON_TI_SETTINGS), .disabled = true, .tooltip = T(TKEY("preset_custom_tooltip"), "Settings changed from a preset.") },
	} };
	int selected = 3;
	for (int i = 0; i < static_cast<int>(kPresets.size()); ++i)
		if (matches(kPresets[static_cast<std::size_t>(i)]))
			selected = i;
	if (const int clicked = Util::SegmentedControl("##RuntimeLODPresets", segments, selected); clicked >= 0 && clicked < static_cast<int>(kPresets.size()))
		apply(kPresets[static_cast<std::size_t>(clicked)]);
}

void RuntimeDynamicLOD::DrawLayers()
{
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	const char* on = T(TKEY("layer_on"), "On");
	const char* off = T(TKEY("layer_off"), "Off");
	const char* toggle = T(TKEY("layer_toggle"), "Turn on or off");

	struct Layer
	{
		const char* icon;
		const char* title;
		bool* enabled;
		const char* detail;
	};
	const char* treeMode = settings.TreeModels == 0 ? T(TKEY("layer_trees_billboards"), "Billboards") : T(TKEY("layer_trees_3d"), "3D");
	const std::array<Layer, 6> layers{ {
		{ ICON_TI_MOUNTAIN, T(TKEY("terrain"), "Terrain"), &settings.Terrain, nullptr },
		{ ICON_TI_BUILDING_CASTLE, T(TKEY("objects"), "Objects"), &settings.Objects, settings.GlowingWindows ? T(TKEY("layer_objects_windows"), "Glow") : nullptr },
		{ ICON_TI_TREES, T(TKEY("trees"), "Trees"), &settings.Trees, treeMode },
		{ ICON_TI_PLANT_2, T(TKEY("grass"), "Grass"), &settings.Grass, nullptr },
		{ ICON_TI_WINDMILL, T(TKEY("dynamic_lod"), "Dynamic"), &settings.DynamicLOD,
			HasDynDOLOD() ? nullptr : T(TKEY("layer_dynamic_needs"), "Needs DynDOLOD NG") },
		{ ICON_TI_EYE_OFF, T(TKEY("occlusion"), "Occlusion"), &settings.Occlusion, nullptr },
	} };

	std::array<Util::OptionCardContent, 6> cards{};
	for (std::size_t i = 0; i < layers.size(); ++i) {
		const auto& layer = layers[i];
		cards[i] = { .icon = layer.icon,
			.title = layer.title,
			.status = *layer.enabled ? on : off,
			.statusColor = *layer.enabled ? palette.SuccessColor : palette.Disable,
			.status2 = *layer.enabled ? layer.detail : nullptr,
			.status2Color = palette.InfoColor,
			.cornerIcon = ICON_TI_POWER,
			.cornerTooltip = toggle,
			.cornerActive = *layer.enabled,
			.unavailable = !*layer.enabled };
	}
	Util::OptionCardClick click;
	if (const int clicked = CardRow("##RuntimeLODLayers", cards, selectedLayer, click); clicked >= 0) {
		selectedLayer = clicked;
		if (click == Util::OptionCardClick::Action)
			*layers[selectedLayer].enabled = !*layers[selectedLayer].enabled;
	}

	selectedLayer = std::clamp(selectedLayer, 0, 5);
	ImGui::Spacing();
	Util::DisableGuard disabled(!*layers[selectedLayer].enabled);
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
}

void RuntimeDynamicLOD::DrawTerrain()
{
	{
		Util::SettingColumns columns("##RuntimeLODTerrain", 3, 12.0f);
		Checkbox(T(TKEY("stochastic"), "Blend Textures"), settings.StochasticTerrain,
			T(TKEY("stochastic_tooltip"), "Bakes landscape textures with stochastic tiling, so distant ground doesn't show a repeating pattern."));
		Checkbox(T(TKEY("vertex_colors"), "Vertex Colours"), settings.TerrainVertexColors,
			T(TKEY("vertex_colors_tooltip"), "Bakes the landscape's vertex colours into the textures, as the game tints near ground. xLODGen's Vertex color."));
		Checkbox(T(TKEY("protect_borders"), "Protect Cell Borders"), settings.ProtectCellBorders,
			T(TKEY("protect_borders_tooltip"), "Keeps every vertex on cell edges, so LOD meets loaded cells without gaps. xLODGen's Protect borders."));
		columns.Next();
		SliderFloat(T(TKEY("terrain_brightness"), "Brightness"), settings.TerrainBrightness, 0.5f, 4.0f, "%.2f",
			T(TKEY("terrain_brightness_tooltip"), "Multiplies baked terrain colour. Raise it if distant ground is darker than near ground. Default 2.15."));
		SliderFloat(T(TKEY("terrain_bias"), "Offset"), settings.TerrainBias, -0.5f, 0.5f, "%.2f",
			T(TKEY("terrain_bias_tooltip"), "Added to baked terrain colour after Brightness. Lower it for more contrast. Default -0.04."));
		SliderFloat(T(TKEY("underwater_depth"), "Underwater Drop"), settings.UnderwaterDepth, 0.0f, 512.0f, "%.0f",
			T(TKEY("underwater_depth_tooltip"), "Lowers terrain under water by this many units, so it doesn't poke through distant water. Default 64."));
		columns.Next();
		SliderFloat(T(TKEY("skirt"), "Skirt"), settings.TerrainSkirt, 0.0f, 1024.0f, "%.0f",
			T(TKEY("skirt_tooltip"), "Depth of the strip hung from each block's edges to hide cracks between LOD levels. Default 256."));
		Choice(T(TKEY("texture_format"), "Format"), settings.TerrainFormat, { "BC7", "BC3", "BC1", T(TKEY("texture_format_rgba8"), "Uncompressed") },
			T(TKEY("texture_format_tooltip"),
				"Compression of terrain LOD textures. BC7: best quality. BC3 and BC1: smaller and quicker, blockier.\n"
				"Uncompressed: largest; only for testing."));
	}
	ImGui::Spacing();
	const std::array<Util::Segment, 4> levels{ {
		{ .label = "LOD4", .tooltip = T(TKEY("lod4_tooltip"), "The nearest LOD, around the loaded cells.") },  // i18n-ignore: LOD level name
		{ .label = "LOD8", .tooltip = T(TKEY("lod8_tooltip"), "Middle distance.") },                           // i18n-ignore: LOD level name
		{ .label = "LOD16", .tooltip = T(TKEY("lod16_tooltip"), "Far distance.") },                            // i18n-ignore: LOD level name
		{ .label = "LOD32", .tooltip = T(TKEY("lod32_tooltip"), "The horizon and the world map.") },           // i18n-ignore: LOD level name
	} };
	selectedTerrainLevel = std::clamp(selectedTerrainLevel, 0, 3);
	if (const int clicked = Util::SegmentedControl("##RuntimeLODTerrainLevel", levels, selectedTerrainLevel); clicked >= 0)
		selectedTerrainLevel = clicked;
	const auto level = static_cast<std::size_t>(selectedTerrainLevel);
	if (level == 0 && globals::features::extendedMaterials.loaded)
		ImGui::TextWrapped("%s", T(TKEY("terrain_lod4_rvt"), "Extended Materials draws LOD4 from the real landscape. The LOD4 made here is used only without it, or where a worldspace has none of its own."));
	{
		Util::SettingColumns columns("##RuntimeLODTerrainLevelOptions", 3, 12.0f);
		SizeChoice(T(TKEY("diffuse_size"), "Diffuse Size"), settings.TerrainDiffuseSize[level],
			T(TKEY("diffuse_size_tooltip"), "Colour texture size of each terrain block at this level. LOD32 is also the world map."));
		columns.Next();
		SizeChoice(T(TKEY("normal_size"), "Normal Size"), settings.TerrainNormalSize[level], T(TKEY("normal_size_tooltip"), "Normal map size of each terrain block at this level."));
		columns.Next();
		SliderFloat(T(TKEY("mesh_error"), "Mesh Error"), settings.TerrainMeshError[level], 8.0f, 1024.0f, "%.0f",
			T(TKEY("mesh_error_tooltip"),
				"How far simplified terrain may stray from the real heights at this level, in game units. xLODGen's Quality.\n"
				"Lower keeps more detail and makes bigger meshes. Defaults 64, 128, 256, 512."));
	}

	constexpr float kLargeGigabytes = 20.0f;
	const float gigabytes = TerrainGigabytes(settings, level);
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	const auto size = I18n::GetSingleton()->Format("feature.runtime_dynamic_lod.terrain_size", { { "size", std::format("{:.1f}", gigabytes) } },
		"About {size} GB of textures for this level with every worldspace.");
	ImGui::TextColored(gigabytes >= kLargeGigabytes ? palette.Warning : palette.Disable, "%s", size.c_str());
}

void RuntimeDynamicLOD::DrawObjects()
{
	{
		Util::SettingColumns columns("##RuntimeLODObjects", 2, 14.0f);
		Checkbox(T(TKEY("glowing_windows"), "Glowing Windows"), settings.GlowingWindows,
			T(TKEY("glowing_windows_tooltip"), "Distant windows light up at night (DynDOLOD's Glow windows). Uses DynDOLOD Resources SE models."));
		Checkbox(T(TKEY("simplify_missing"), "Simplify Models Without LOD"), settings.SimplifyMissing,
			T(TKEY("simplify_missing_tooltip"), "Generates LOD from the full model for objects whose mod ships none. Off leaves them out."));
		columns.Next();
		Checkbox(T(TKEY("remove_hidden_faces"), "Cut Faces Below Terrain"), settings.RemoveHiddenFaces,
			T(TKEY("remove_hidden_faces_tooltip"), "Drops the parts of LOD models buried in the ground. Smaller and faster to draw."));
		Checkbox(T(TKEY("prefer_plugin_lod"), "Prefer Plugin LOD Models"), settings.PreferPluginLOD,
			T(TKEY("prefer_plugin_lod_tooltip"), "Uses the LOD models named in plugin records over those found by file name in meshes\\lod.\nOff lets LOD model mods win, as DynDOLOD does by default."));
	}
	Util::SettingColumns columns("##RuntimeLODObjectSizes", 2, 14.0f);
	SizeChoice(T(TKEY("object_atlas_size"), "Atlas Size"), settings.ObjectAtlasSize,
		T(TKEY("object_atlas_size_tooltip"), "Size of each object texture in the LOD atlas. Larger is sharper and uses more VRAM. Default 1024."));
	columns.Next();
	Choice(T(TKEY("transparent_edges"), "Cut-out Edges"), settings.TransparentEdges,
		{ T(TKEY("transparent_edges_off"), "Unchanged"), T(TKEY("transparent_edges_create"), "Fill When Missing"), T(TKEY("transparent_edges_force"), "Always Fill") },
		T(TKEY("transparent_edges_tooltip"),
			"Colour of the transparent pixels around leaves and fences, which blend in at a distance.\n"
			"Filling them with the texture's average colour stops dark or white outlines."));
}

void RuntimeDynamicLOD::DrawTrees()
{
	{
		Util::SettingColumns columns("##RuntimeLODTrees", 2, 14.0f);
		Choice(T(TKEY("tree_models"), "3D Trees"), settings.TreeModels,
			{ T(TKEY("tree_models_off"), "Off"), T(TKEY("tree_models_missing"), "Make Missing"), T(TKEY("tree_models_all"), "Make All") },
			T(TKEY("tree_models_tooltip"),
				"Simplified 3D models for distant trees (DynDOLOD's Ultra trees).\n"
				"Make Missing: only trees with no shipped 3D LOD. Make All: replaces shipped ones too.\n"
				"Better from above and at angles; more VRAM and GPU time."));
		Choice(T(TKEY("tree_billboards"), "Billboards"), settings.TreeBillboards,
			{ T(TKEY("tree_billboards_missing"), "Render Missing"), T(TKEY("tree_billboards_always"), "Render All"), T(TKEY("tree_billboards_never"), "Never") },
			T(TKEY("tree_billboards_tooltip"),
				"Flat tree images for the distance, as TexGen makes.\n"
				"Render Missing: only trees whose mod has none. Render All: re-renders every tree to match your tree mods.\n"
				"Never: trees without a billboard get no LOD."));
		columns.Next();
		SizeChoice(T(TKEY("billboard_size"), "Billboard Size"), settings.BillboardSize,
			T(TKEY("billboard_size_tooltip"), "Size of rendered tree billboards. Larger is sharper and uses more VRAM. Default 256."));
		SliderFloat(T(TKEY("crown_brightness"), "Leaf Brightness"), settings.TreeCrownBrightness, 0.1f, 3.0f, "%.2f",
			T(TKEY("crown_brightness_tooltip"), "Lower it if distant forests look lighter than near ones."));
		SliderFloat(T(TKEY("trunk_brightness"), "Trunk Brightness"), settings.TreeTrunkBrightness, 0.1f, 3.0f, "%.2f",
			T(TKEY("trunk_brightness_tooltip"), "Brightness of trunks and branches in tree LOD."));
	}
	Util::SettingColumns columns("##RuntimeLODLargeTrees", 2, 14.0f);
	Util::DisableGuard noLargeTrees(!settings.Objects || !settings.DynamicLOD);
	Checkbox(T(TKEY("large_trees"), "Full Trees Further Out"), settings.LargeTrees,
		T(TKEY("large_trees_tooltip"),
			"Big trees keep their full model out to uLargeRefLODGridSize (DynDOLOD's Large option).\n"
			"Needs Objects and Dynamic. Costs performance."));
	columns.Next();
	Util::DisableGuard noTreeSize(!settings.LargeTrees);
	SliderFloat(T(TKEY("large_tree_size"), "Min Tree Size"), settings.LargeTreeSize, 100.0f, 2000.0f, "%.0f",
		T(TKEY("large_tree_size_tooltip"), "Trees at least this large (radius in units) keep their full model. Lower means more trees. Default 400."));
}

void RuntimeDynamicLOD::DrawGrass()
{
	Util::SettingColumns columns("##RuntimeLODGrass", 2, 14.0f);
	SliderFloat(T(TKEY("grass_density"), "Density"), settings.GrassDensity, 1.0f, 100.0f, "%.0f%%",
		T(TKEY("grass_density_tooltip"),
			"Share of cached grass that gets a distant billboard. Default 20.\n"
			"Needs a grass cache made with No Grass In Objects."));
	columns.Next();
	Choice(T(TKEY("grass_mode"), "Starts At"), settings.GrassMode, { T(TKEY("grass_mode_1"), "Loaded Cells"), T(TKEY("grass_mode_2"), "Large Ref Grid") },
		T(TKEY("grass_mode_tooltip"),
			"Where grass LOD takes over from real grass. Loaded Cells is faster; Large Ref Grid looks better.\n"
			"Must match DynDOLODGrassMode in No Grass In Objects' settings."),
		1);
}

void RuntimeDynamicLOD::DrawDynamic()
{
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	if (!HasDynDOLOD())
		IconText(ICON_TI_ALERT_TRIANGLE, palette.Warning, T(TKEY("dyndolod_runtime_missing"), "DynDOLOD NG isn't installed, so only static LOD is made."));
	Util::SettingColumns columns("##RuntimeLODDynamic", 3, 10.0f);
	Checkbox(T(TKEY("fake_lights"), "Fake Lights"), settings.FakeLights,
		T(TKEY("fake_lights_tooltip"), "A glow at distant light sources such as city lights at night. Uses DynDOLOD Resources SE models."));
	columns.Next();
	GridSlider(T(TKEY("near_grid"), "Near Grid"), settings.NearGrid, 5, 31,
		T(TKEY("near_grid_tooltip"), "Cells across where dynamic LOD uses its closer models. DynDOLOD's NearGridsToLoad, default 11."));
	columns.Next();
	GridSlider(T(TKEY("far_grid"), "Far Grid"), settings.FarGrid, 5, 61,
		T(TKEY("far_grid_tooltip"), "Cells across where dynamic LOD shows at all. Larger costs a lot. DynDOLOD's FarGridsToLoad, default 21."));
	settings.FarGrid = std::max(settings.FarGrid, settings.NearGrid);
}

void RuntimeDynamicLOD::DrawOcclusion()
{
	Choice(T(TKEY("occlusion_quality"), "Quality"), settings.OcclusionQuality,
		{ T(TKEY("occlusion_quality_1"), "Low"), T(TKEY("occlusion_quality_2"), "Medium"), T(TKEY("occlusion_quality_3"), "High") },
		T(TKEY("occlusion_quality_tooltip"),
			"Viewpoints tested per cell: Low 1, Medium 5, High 16.\n"
			"High hides more LOD but can make the run many times longer. Medium is DynDOLOD's default."),
		1);
}

void RuntimeDynamicLOD::DrawGeneral()
{
	Util::SectionCard card("##RuntimeLODGeneral", ICON_TI_SETTINGS, T(TKEY("general_card"), "General"));
	{
		Util::DisableGuard disabled(!settings.MakeLOD);
		{
			Util::SettingColumns columns("##RuntimeLODGeneralColumns", 2, 12.0f);
			Util::FitNextItemWithLabel(T(TKEY("worldspaces"), "Worldspaces"));
			ImGui::InputTextWithHint(T(TKEY("worldspaces"), "Worldspaces"), T(TKEY("worldspaces_all"), "All"), &settings.Worldspaces);
			Tooltip(T(TKEY("worldspaces_tooltip"), "Comma-separated EditorIDs, such as Tamriel, DLC2SolstheimWorld. Empty builds every worldspace with LOD."));
			columns.Next();
			Util::FitNextItemWithLabel(T(TKEY("threads"), "Threads"));
			ImGui::SliderInt(T(TKEY("threads"), "Threads"), &settings.Threads, 0, static_cast<int>(std::max(1u, std::thread::hardware_concurrency())),
				settings.Threads > 0 ? "%d" : T(TKEY("threads_auto"), "Auto"), ImGuiSliderFlags_AlwaysClamp);
			Tooltip(T(TKEY("threads_tooltip"), "CPU threads for the build. Auto leaves a quarter of them free, so the computer stays responsive."));
		}

		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(T(TKEY("seasons"), "Seasons"));
		Tooltip(T(TKEY("seasons_tooltip"), "Extra object and tree LOD for Seasons of Skyrim. Tick only the seasons your mods cover; each adds build time and disk space."));
		for (auto [label, value] : { std::pair{ T(TKEY("season_winter"), "Winter"), &settings.SeasonWinter }, std::pair{ T(TKEY("season_spring"), "Spring"), &settings.SeasonSpring },
				 std::pair{ T(TKEY("season_summer"), "Summer"), &settings.SeasonSummer }, std::pair{ T(TKEY("season_autumn"), "Autumn"), &settings.SeasonAutumn } }) {
			ImGui::SameLine();
			ImGui::Checkbox(label, value);
		}
	}
	Checkbox(T(TKEY("fix_large_references"), "Fix Large References"), settings.FixLargeReferences,
		T(TKEY("fix_large_references_tooltip"),
			"Hides a large reference's LOD once its full model has loaded, where the game leaves both visible and they flicker.\n"
			"Works with any LOD, including DynDOLOD's."));
	Checkbox(T(TKEY("skip_hidden"), "Skip Hidden LOD"), settings.SkipHidden,
		T(TKEY("skip_hidden_tooltip"),
			"Doesn't draw distant objects and land that mountains or buildings hide. Works with any LOD and takes effect at once.\n"
			"Turn it off if parts of the distance disappear."));
}

void RuntimeDynamicLOD::DrawOutput()
{
	Util::SectionCard card("##RuntimeLODOutput", ICON_TI_FOLDER_OPEN, T(TKEY("output"), "Output"));
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	Checkbox(T(TKEY("output_to_mod"), "Save as a Mod"), settings.OutputToMod,
		T(TKEY("output_to_mod_tooltip"),
			"Writes LOD into its own folder in MO2's mods folder, listed like any other mod.\n"
			"Off writes into Data: MO2's overwrite, or the game's Data folder with Vortex or a manual install.\n"
			"A new LOD mod needs enabling in MO2, then a restart."));
	if (!settings.OutputToMod)
		return;

	const auto& found = FindModsFolder();
	{
		Util::SettingColumns columns("##RuntimeLODOutputColumns", 2, 14.0f);
		Util::FitNextItemWithLabel(T(TKEY("output_mod"), "Mod Name"));
		ImGui::InputText(T(TKEY("output_mod"), "Mod Name"), &settings.OutputMod);
		Tooltip(T(TKEY("output_mod_tooltip"), "The mod's folder name in MO2."));
		columns.Next();
		const auto hint = found ? found->u8string() : std::u8string();
		const float browse = ImGui::GetFrameHeight();
		ImGui::SetNextItemWidth(std::max(1.0f, ImGui::GetContentRegionAvail().x - browse - ImGui::GetStyle().ItemInnerSpacing.x));
		ImGui::InputTextWithHint("##RuntimeLODModsFolder", found ? reinterpret_cast<const char*>(hint.c_str()) : T(TKEY("mods_folder_none"), "Mods folder not found"), &settings.ModsFolder);
		Tooltip(T(TKEY("mods_folder_tooltip"), "MO2's mods folder. Leave empty to use the one Community Shaders is installed in."));
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
		if (Util::LabeledButton("##RuntimeLODChooseMods", Icons::TI(ICON_TI_FOLDER_OPEN), nullptr, ImVec2(browse, browse))) {
			const auto title = stl::utf8_to_utf16(T(TKEY("mods_folder_title"), "Choose MO2's mods folder")).value_or(L"");
			if (const auto chosen = Util::ShowFolderDialog(title.c_str()); !chosen.paths.empty())
				settings.ModsFolder = reinterpret_cast<const char*>(chosen.paths.front().u8string().c_str());
		}
		Tooltip(T(TKEY("mods_folder_choose"), "Choose a folder"));
	}
	try {
		const auto folder = OutputFolder(settings);
		ImGui::TextColored(palette.Disable, "%s", reinterpret_cast<const char*>(folder.u8string().c_str()));
	} catch (const std::exception& error) {
		ImGui::TextColored(palette.Warning, "%s", error.what());
	}
}

void RuntimeDynamicLOD::DrawOtherLODTools()
{
	Util::SectionCard card("##RuntimeLODOtherTools", ICON_TI_INFO_CIRCLE, T(TKEY("other_tools"), "With DynDOLOD or xLODGen"));
	const auto& palette = globals::menu->GetTheme().StatusPalette;
	const bool otherActive = status.outcome == Outcome::OtherLOD;
	const bool runtime = HasDynDOLOD();
	struct Row
	{
		const char* icon;
		ImVec4 color;
		const char* text;
	};
	const std::array<Row, 3> rows{ {
		{ otherActive ? ICON_TI_ALERT_TRIANGLE : ICON_TI_STACK_3, otherActive ? palette.Warning : palette.InfoColor,
			T(TKEY("other_tools_output_text"), "An active DynDOLOD.esm, DynDOLOD.esp or Oculory LOD.esp turns this off. Disable that output to use this.") },
		{ runtime ? ICON_TI_CIRCLE_CHECK : ICON_TI_WINDMILL, runtime ? palette.SuccessColor : palette.InfoColor,
			T(TKEY("other_tools_runtime_text"), "Keep DynDOLOD DLL NG and DynDOLOD Resources SE installed: dynamic LOD, glow windows and fake lights need them.") },
		{ ICON_TI_MOUNTAIN, palette.InfoColor,
			T(TKEY("other_tools_xlodgen_text"), "Terrain and object LOD from here override xLODGen's. Turn off Terrain or Objects to keep theirs.") },
	} };
	if (!ImGui::BeginTable("##RuntimeLODOtherToolsRows", 2, ImGuiTableFlags_SizingFixedFit))
		return;
	ImGui::TableSetupColumn("##Icon", ImGuiTableColumnFlags_WidthFixed);    // i18n-ignore: layout column id
	ImGui::TableSetupColumn("##Text", ImGuiTableColumnFlags_WidthStretch);  // i18n-ignore: layout column id
	for (const auto& row : rows) {
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		Icon(row.icon, row.color);
		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", row.text);
	}
	ImGui::EndTable();
}

void RuntimeDynamicLOD::DrawSettings()
{
	DrawStatusCard();
	{
		Util::DisableGuard disabled(!settings.MakeLOD);
		{
			Util::SectionCard card("##RuntimeLODLayersCard", ICON_TI_STACK_3, T(TKEY("layers"), "What to Build"));
			DrawPresets();
			DrawLayers();
		}
	}
	DrawGeneral();
	{
		Util::DisableGuard disabled(!settings.MakeLOD);
		DrawOutput();
	}
	DrawOtherLODTools();
}

#undef I18N_KEY_PREFIX
