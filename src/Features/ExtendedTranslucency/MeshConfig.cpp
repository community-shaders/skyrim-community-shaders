#include "MeshConfig.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../I18n/I18n.h"
#include "../../Menu/MenuIcons.h"
#include "../../Util.h"
#include "../../Utils/UI.h"

#define I18N_KEY_PREFIX "feature.extended_translucency."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedTranslucency::MaterialParams,
	AlphaMode,
	AlphaReduction,
	AlphaIncrease,
	AlphaSoftness,
	AlphaStrength,
	ThreadThickness,
	StretchStrength,
	UseNormalMap,
	GlassIOR,
	WetnessStrength,
	FiberIOR,
	WetnessSwelling);

namespace ETMeshConfig
{
	namespace
	{
		constexpr const char* kFilePath = "Data/SKSE/Plugins/CommunityShaders/ExtendedTranslucency/MeshOverrides.json";
		constexpr int kFormatVersion = 1;
		constexpr size_t kMaxCacheEntries = 8192;
		constexpr size_t kMaxRecords = 2048;
		constexpr int kCaptureFrames = 45;

		std::shared_mutex g_mutex;  // guards presets, overrides, cache, dirty
		std::map<std::string, Params> g_presets;
		std::map<std::string, MeshOverride> g_overrides;
		std::atomic<uint64_t> g_generation{ 1 };
		bool g_dirty = false;

		struct CacheEntry
		{
			uint64_t generation = 0;
			const void* name = nullptr;
			const void* vertexBuffer = nullptr;
			size_t keyHash = 0;
			std::string key;
			LookupResult result;
		};
		std::unordered_map<const RE::BSGeometry*, CacheEntry> g_cache;

		std::mutex g_captureMutex;  // guards records
		std::vector<MeshInfo> g_records;
		std::unordered_set<std::string> g_recordedKeys;
		std::atomic<int> g_captureFrames{ 0 };
		std::atomic<size_t> g_highlightHash{ 0 };
		std::atomic<bool> g_hasOverrides{ false };  // lets Lookup skip all work when nothing is configured
		std::atomic<bool> g_autoSave{ true };
		std::atomic<int> g_autoSaveFrames{ 0 };
		constexpr int kAutoSaveDelayFrames = 20;

		// --- Mesh identity -------------------------------------------------------------------------

		std::string NormalizePath(const char* a_path)
		{
			if (!a_path || !*a_path) {
				return {};
			}
			std::string path(a_path);
			std::ranges::transform(path, path.begin(), [](unsigned char c) { return c == '\\' ? '/' : static_cast<char>(std::tolower(c)); });
			constexpr std::string_view dataPrefix = "data/";
			constexpr std::string_view meshPrefix = "meshes/";
			if (path.starts_with(dataPrefix)) {
				path.erase(0, dataPrefix.size());
			}
			if (path.starts_with(meshPrefix)) {
				path.erase(0, meshPrefix.size());
			}
			return path;
		}

		bool Within(const RE::NiAVObject* a_object, const RE::NiAVObject* a_root)
		{
			if (!a_root) {
				return false;
			}
			for (auto* current = a_object; current; current = current->parent) {
				if (current == a_root) {
					return true;
				}
			}
			return false;
		}

		std::string ReferenceName(RE::TESObjectREFR* a_ref)
		{
			if (!a_ref) {
				return {};
			}
			if (const char* name = a_ref->GetDisplayFullName(); name && *name) {
				return name;
			}
			if (const auto* base = a_ref->GetBaseObject()) {
				if (const char* name = base->GetName(); name && *name) {
					return name;
				}
			}
			return std::format("{:08X}", a_ref->GetFormID());
		}

		size_t HashKey(const std::string& a_key)
		{
			return std::hash<std::string>{}(a_key);
		}

		const char* MeshKeySeparator() { return "|"; }

		// --- Persistence ---------------------------------------------------------------------------

		const char* ModeName(Mode a_mode)
		{
			switch (a_mode) {
			case Mode::Default:
				return "Default";
			case Mode::Disabled:
				return "Disabled";
			case Mode::Preset:
				return "Preset";
			case Mode::Custom:
				return "Custom";
			default:
				return "Automatic";
			}
		}

		Mode ParseMode(const std::string& a_name)
		{
			if (a_name == "Default")
				return Mode::Default;
			if (a_name == "Disabled")
				return Mode::Disabled;
			if (a_name == "Preset")
				return Mode::Preset;
			if (a_name == "Custom")
				return Mode::Custom;
			return Mode::Automatic;
		}

		Params ParseParams(const json& a_json)
		{
			Params params = a_json.get<Params>();
			ExtendedTranslucency::SanitizeParams(params, Params{});
			return params;
		}

		LookupResult ResolveKeyLocked(const std::string& a_key)
		{
			auto it = g_overrides.find(a_key);
			if (it == g_overrides.end()) {
				const auto wildcard = a_key.substr(0, a_key.find(MeshKeySeparator())) + MeshKeySeparator() + "*";
				it = g_overrides.find(wildcard);
			}
			LookupResult result;
			if (it == g_overrides.end()) {
				return result;
			}
			const auto& entry = it->second;
			switch (entry.mode) {
			case Mode::Default:
				result.kind = LookupKind::UseDefault;
				break;
			case Mode::Disabled:
				result.kind = LookupKind::Disabled;
				break;
			case Mode::Preset:
				if (const auto preset = g_presets.find(entry.preset); preset != g_presets.end()) {
					result.kind = LookupKind::Params;
					result.params = preset->second;
				}
				break;
			case Mode::Custom:
				result.kind = LookupKind::Params;
				result.params = entry.custom;
				break;
			default:
				break;
			}
			return result;
		}

		void MarkChangedLocked()
		{
			g_dirty = true;
			g_hasOverrides = !g_overrides.empty();
			++g_generation;
			if (g_autoSave.load(std::memory_order_relaxed)) {
				g_autoSaveFrames.store(kAutoSaveDelayFrames, std::memory_order_relaxed);
			}
		}

		void SetOverride(const std::string& a_key, MeshOverride a_override)
		{
			std::unique_lock lock(g_mutex);
			if (a_override.mode == Mode::Automatic) {
				g_overrides.erase(a_key);
			} else {
				g_overrides[a_key] = std::move(a_override);
			}
			MarkChangedLocked();
		}

		MeshOverride GetOverride(const std::string& a_key)
		{
			std::shared_lock lock(g_mutex);
			const auto it = g_overrides.find(a_key);
			return it != g_overrides.end() ? it->second : MeshOverride{};
		}

		std::string UniquePresetNameLocked(const std::string& a_base)
		{
			if (!a_base.empty() && !g_presets.contains(a_base)) {
				return a_base;
			}
			const std::string stem = a_base.empty() ? "Preset" : a_base;
			for (int i = 2;; ++i) {
				auto candidate = std::format("{} {}", stem, i);
				if (!g_presets.contains(candidate)) {
					return candidate;
				}
			}
		}

		std::string AddPreset(const std::string& a_name, const Params& a_params)
		{
			std::unique_lock lock(g_mutex);
			const auto name = UniquePresetNameLocked(a_name);
			g_presets[name] = a_params;
			MarkChangedLocked();
			return name;
		}

		void SetPresetParams(const std::string& a_name, const Params& a_params)
		{
			std::unique_lock lock(g_mutex);
			if (const auto it = g_presets.find(a_name); it != g_presets.end()) {
				it->second = a_params;
				MarkChangedLocked();
			}
		}

		std::string RenamePreset(const std::string& a_old, const std::string& a_new)
		{
			std::unique_lock lock(g_mutex);
			const auto it = g_presets.find(a_old);
			if (it == g_presets.end() || a_new.empty() || a_new == a_old || g_presets.contains(a_new)) {
				return a_old;
			}
			g_presets[a_new] = it->second;
			g_presets.erase(a_old);
			for (auto& [key, entry] : g_overrides) {
				if (entry.mode == Mode::Preset && entry.preset == a_old) {
					entry.preset = a_new;
				}
			}
			MarkChangedLocked();
			return a_new;
		}

		void DeletePreset(const std::string& a_name)
		{
			std::unique_lock lock(g_mutex);
			if (g_presets.erase(a_name) == 0) {
				return;
			}
			std::erase_if(g_overrides, [&](const auto& item) {
				return item.second.mode == Mode::Preset && item.second.preset == a_name;
			});
			MarkChangedLocked();
		}

		size_t PresetUseCountLocked(const std::string& a_name)
		{
			return static_cast<size_t>(std::ranges::count_if(g_overrides, [&](const auto& item) {
				return item.second.mode == Mode::Preset && item.second.preset == a_name;
			}));
		}

		// --- UI ------------------------------------------------------------------------------------

		std::vector<MeshInfo> SnapshotRecords()
		{
			std::scoped_lock lock(g_captureMutex);
			return g_records;
		}

		void TriggerCapture()
		{
			{
				std::scoped_lock lock(g_captureMutex);
				g_records.clear();
				g_recordedKeys.clear();
			}
			g_captureFrames = kCaptureFrames;
		}

		const char* CategoryLabel(Category a_category)
		{
			switch (a_category) {
			case Category::Armor:
				return T(TKEY("category_armor"), "Armor & Clothing");
			case Category::Weapon:
				return T(TKEY("category_weapon"), "Weapons");
			case Category::HeadHair:
				return T(TKEY("category_head"), "Head & Hair");
			case Category::ActorOther:
				return T(TKEY("category_actor_other"), "Other Actor Parts");
			case Category::World:
				return T(TKEY("category_world"), "World Objects");
			case Category::Effect:
				return T(TKEY("category_effect"), "Effects (Additive)");
			default:
				return T(TKEY("category_unknown"), "Unknown");
			}
		}

		// Effective result for one captured mesh, using the current configuration.
		struct Effective
		{
			bool affected = false;
			std::string label;
		};

		Effective EvaluateEffective(const MeshInfo& a_info)
		{
			const auto& defaults = globals::features::extendedTranslucency.settings;
			Effective eff;
			LookupResult lookup;
			{
				std::shared_lock lock(g_mutex);
				lookup = ResolveKeyLocked(a_info.key);
			}
			switch (lookup.kind) {
			case LookupKind::Disabled:
				eff.affected = true;
				eff.label = T(TKEY("state_disabled"), "Disabled (override)");
				return eff;
			case LookupKind::UseDefault:
				eff.affected = defaults.AlphaMode != ExtendedTranslucency::MaterialModel::Disabled;
				eff.label = T(TKEY("state_default_override"), "Default (override)");
				return eff;
			case LookupKind::Params:
				eff.affected = true;
				eff.label = T(TKEY("state_params_override"), "Override");
				return eff;
			default:
				break;
			}
			if (a_info.nifModel != 0) {
				eff.affected = true;
				eff.label = a_info.nifModel < ExtendedTranslucency::MaterialModel::Count ?
				                T(TKEY("state_nif"), "NIF extra data") :
				                T(TKEY("state_nif_disabled"), "Disabled (NIF)");
				return eff;
			}
			if (!ExtendedTranslucency::DefaultAppliesTo(a_info.skinned, a_info.additive)) {
				eff.label = a_info.additive ? T(TKEY("state_skipped_additive"), "Skipped (additive)") : T(TKEY("state_skipped_static"), "Skipped (not skinned)");
				return eff;
			}
			eff.affected = defaults.AlphaMode != ExtendedTranslucency::MaterialModel::Disabled;
			eff.label = T(TKEY("state_default"), "Default");
			return eff;
		}

		enum class PopupTarget : int
		{
			None,
			Preset,
			MeshCustom
		};

		struct ParamsEditorPopupState
		{
			PopupTarget target = PopupTarget::None;
			std::string key;
			std::string title;
			bool shouldOpen = false;
		};

		ParamsEditorPopupState g_popup;

		void OpenParamsPopup(PopupTarget a_target, const std::string& a_key, const std::string& a_title)
		{
			g_popup.target = a_target;
			g_popup.key = a_key;
			g_popup.title = a_title;
			g_popup.shouldOpen = true;
		}

		void DrawParamsEditorPopup()
		{
			if (g_popup.target == PopupTarget::None) {
				g_popup.shouldOpen = false;
				return;
			}

			const std::string windowTitle = std::string(T(TKEY("popup_title"), "Edit Parameters")) + "###ETParamsEditorPopup";
			if (g_popup.shouldOpen) {
				ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
				ImGui::SetNextWindowFocus();
				g_popup.shouldOpen = false;
			}

			ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * 26.0f, 0.0f), ImVec2(ImGui::GetFontSize() * 44.0f, FLT_MAX));
			bool open = true;
			if (Util::BeginWithRoundedClose(windowTitle.c_str(), &open, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
				const char* kindLabel = g_popup.target == PopupTarget::Preset ?
				                            T(TKEY("popup_target_preset"), "Preset") :
				                            T(TKEY("popup_target_mesh"), "Mesh Override");
				ImGui::TextDisabled("%s: %s", kindLabel, g_popup.title.c_str());
				ImGui::Separator();

				if (g_popup.target == PopupTarget::Preset) {
					Params params;
					bool exists = false;
					{
						std::shared_lock lock(g_mutex);
						if (const auto it = g_presets.find(g_popup.key); it != g_presets.end()) {
							params = it->second;
							exists = true;
						}
					}
					if (!exists) {
						open = false;
					} else {
						static std::string nameFor;
						static std::string nameBuffer;
						if (nameFor != g_popup.key) {
							nameFor = g_popup.key;
							nameBuffer = g_popup.key;
						}
						char buffer[128];
						std::snprintf(buffer, sizeof(buffer), "%s", nameBuffer.c_str());
						ImGui::PushID("ETPopupPreset");
						if (ImGui::InputText(T(TKEY("preset_name"), "Name"), buffer, sizeof(buffer))) {
							nameBuffer = buffer;
						}
						if (ImGui::IsItemDeactivatedAfterEdit()) {
							const auto renamed = RenamePreset(g_popup.key, nameBuffer);
							g_popup.key = renamed;
							g_popup.title = renamed;
							nameFor = renamed;
							nameBuffer = renamed;
						}
						if (ExtendedTranslucency::DrawMaterialParamsEditor(params)) {
							SetPresetParams(g_popup.key, params);
						}
						ImGui::PopID();
					}
				} else if (g_popup.target == PopupTarget::MeshCustom) {
					auto current = GetOverride(g_popup.key);
					if (current.mode != Mode::Custom) {
						open = false;
					} else {
						ImGui::PushID("ETPopupMesh");
						if (ExtendedTranslucency::DrawMaterialParamsEditor(current.custom)) {
							SetOverride(g_popup.key, current);
						}
						ImGui::PopID();
					}
				}

				ImGui::Separator();
				if (Util::Button(T(TKEY("popup_close"), "Close")) ||
					(ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && ImGui::IsKeyPressed(ImGuiKey_Escape))) {
					open = false;
				}
			}
			ImGui::End();
			if (!open) {
				g_popup.target = PopupTarget::None;
			}
		}

		const char* BaseModelLabel(ExtendedTranslucency::BaseModel a_base)
		{
			switch (a_base) {
			case ExtendedTranslucency::BaseModel::RimLight:
				return T(TKEY("base_rim_light"), "Rim Light");
			case ExtendedTranslucency::BaseModel::Isotropic:
				return T(TKEY("base_isotropic"), "Isotropic Fabric");
			case ExtendedTranslucency::BaseModel::Anisotropic:
				return T(TKEY("base_anisotropic"), "Anisotropic Fabric");
			case ExtendedTranslucency::BaseModel::BeerLambertSlab:
				return T(TKEY("base_beer_lambert_slab"), "Beer-Lambert Slab");
			case ExtendedTranslucency::BaseModel::DielectricGlass:
				return T(TKEY("base_dielectric_glass"), "Dielectric Glass");
			default:
				return T(TKEY("base_disabled"), "Disabled");
			}
		}

		void DrawPresetsUI()
		{
			if (Util::Button(T(TKEY("preset_new"), "New Preset"))) {
				const auto& defaults = globals::features::extendedTranslucency.settings;
				const auto created = AddPreset(T(TKEY("preset_default_name"), "New Preset"), static_cast<const Params&>(defaults));
				OpenParamsPopup(PopupTarget::Preset, created, created);
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_new_tooltip"), "Create a preset from the current default settings."));
			}

			struct PresetRow
			{
				std::string name;
				uint32_t alphaMode = 0;
				size_t uses = 0;
			};
			std::vector<PresetRow> presetRows;
			{
				std::shared_lock lock(g_mutex);
				presetRows.reserve(g_presets.size());
				for (const auto& [name, params] : g_presets) {
					presetRows.push_back({ name, params.AlphaMode, PresetUseCountLocked(name) });
				}
			}

			if (presetRows.empty()) {
				ImGui::TextDisabled("%s", T(TKEY("preset_empty"), "No presets yet. Presets are shared parameter sets: editing one changes every mesh that uses it."));
				return;
			}

			std::string pendingDelete;

			const float actionsWidth = Util::IconButtonSize() * 3.0f + ImGui::GetStyle().ItemSpacing.x * 2.0f + ImGui::GetStyle().CellPadding.x * 2.0f;
			if (ImGui::BeginTable("##etpresets", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp)) {
				ImGui::TableSetupColumn(T(TKEY("preset_col_name"), "Name"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
				ImGui::TableSetupColumn(T(TKEY("preset_col_model"), "Model"), ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 11.0f);
				ImGui::TableSetupColumn(T(TKEY("preset_col_meshes"), "Meshes"), ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 4.5f);
				ImGui::TableSetupColumn(T(TKEY("preset_col_actions"), "Actions"), ImGuiTableColumnFlags_WidthFixed, actionsWidth);
				ImGui::TableHeadersRow();

				for (const auto& row : presetRows) {
					ImGui::TableNextRow();
					ImGui::PushID(row.name.c_str());

					ImGui::TableSetColumnIndex(0);
					ImGui::TextUnformatted(row.name.c_str());

					ImGui::TableSetColumnIndex(1);
					ImGui::TextUnformatted(BaseModelLabel(ExtendedTranslucency::DecomposeModel(row.alphaMode).base));

					ImGui::TableSetColumnIndex(2);
					ImGui::Text("%zu", row.uses);

					ImGui::TableSetColumnIndex(3);
					if (Util::IconButton("##edit", Icons::TI(ICON_TI_PENCIL), T(TKEY("preset_edit"), "Edit"))) {
						OpenParamsPopup(PopupTarget::Preset, row.name, row.name);
					}
					ImGui::SameLine();
					if (Util::IconButton("##duplicate", Icons::TI(ICON_TI_COPY), T(TKEY("preset_duplicate"), "Duplicate"))) {
						Params copy;
						{
							std::shared_lock lock(g_mutex);
							if (const auto it = g_presets.find(row.name); it != g_presets.end()) {
								copy = it->second;
							}
						}
						AddPreset(row.name + " " + T(TKEY("preset_copy_suffix"), "Copy"), copy);
					}
					ImGui::SameLine();
					if (Util::IconButton("##delete", Icons::TI(ICON_TI_TRASH), T(TKEY("preset_delete_tooltip"), "Delete this preset. Meshes using it return to Automatic."), false, Util::DestructiveIconColor())) {
						pendingDelete = row.name;
					}

					ImGui::PopID();
				}
				ImGui::EndTable();
			}

			if (!pendingDelete.empty()) {
				if (g_popup.target == PopupTarget::Preset && g_popup.key == pendingDelete) {
					g_popup.target = PopupTarget::None;
				}
				DeletePreset(pendingDelete);
			}
		}

		struct BrowserState
		{
			std::array<bool, static_cast<size_t>(Category::Count)> categoryShown{};
			char search[128]{};
			bool initialised = false;
			std::string selectedKey;
			std::unordered_set<std::string> selectedKeys;
			bool highlight = true;
		};

		void ApplyModeToKey(const std::string& a_key, Mode a_mode, const std::string& a_preset)
		{
			MeshOverride ov;
			ov.mode = a_mode;
			if (a_mode == Mode::Preset) {
				ov.preset = a_preset;
				if (ov.preset.empty()) {
					return;
				}
			} else if (a_mode == Mode::Custom) {
				// Start from whatever the mesh currently resolves to.
				ov.custom = static_cast<const Params&>(globals::features::extendedTranslucency.settings);
			}
			SetOverride(a_key, std::move(ov));
		}

		void DrawBrowserUI()
		{
			static BrowserState state;
			if (!state.initialised) {
				state.categoryShown.fill(true);
				state.initialised = true;
			}

			const bool capturing = g_captureFrames.load() > 0;
			if (Util::LabeledButton("##RefreshMeshes", Icons::TI(ICON_TI_REFRESH), capturing ? T(TKEY("refreshing_list"), "Refreshing...") : T(TKEY("refresh_list"), "Refresh List"))) {
				TriggerCapture();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("capture_scene_tooltip"), "Collect every translucent mesh drawn over the next moments. Meshes without alpha blending are not affected by this feature and are not listed. Move the camera first so everything you want is on screen."));
			}
			ImGui::SameLine();
			if (ImGui::Button(T(TKEY("save_json"), "Save"))) {
				Save();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("save_json_tooltip"), "Write presets and mesh overrides to Data/SKSE/Plugins/CommunityShaders/ExtendedTranslucency/MeshOverrides.json."));
			}
			ImGui::SameLine();
			if (ImGui::Button(T(TKEY("reload_json"), "Reload"))) {
				Load();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("reload_json_tooltip"), "Discard unsaved changes and reload the file from disk."));
			}
			ImGui::SameLine();
			bool autoSave = g_autoSave.load(std::memory_order_relaxed);
			if (ImGui::Checkbox(T(TKEY("auto_save"), "Auto-save"), &autoSave)) {
				g_autoSave.store(autoSave, std::memory_order_relaxed);
				if (autoSave && IsDirty()) {
					Save();
				} else if (!autoSave) {
					g_autoSaveFrames.store(0, std::memory_order_relaxed);
				}
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("auto_save_tooltip"), "Automatically save preset and per-mesh configuration edits to MeshOverrides.json."));
			}
			if (IsDirty()) {
				ImGui::SameLine();
				ImGui::TextDisabled("%s", T(TKEY("unsaved_changes"), "(unsaved changes)"));
			}

			auto records = SnapshotRecords();
			ImGui::TextDisabled(T(TKEY("capture_count"), "%zu mesh(es) captured"), records.size());

			std::string needle = state.search;
			std::ranges::transform(needle, needle.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

			struct Row
			{
				const MeshInfo* info;
				Effective effective;
			};
			std::vector<Row> rows;
			for (const auto& info : records) {
				if (!state.categoryShown[static_cast<size_t>(info.category)]) {
					continue;
				}
				if (!needle.empty()) {
					std::string haystack = info.key + " " + info.owner + " " + info.item;
					std::ranges::transform(haystack, haystack.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					if (!haystack.contains(needle)) {
						continue;
					}
				}
				auto effective = EvaluateEffective(info);
				if (!effective.affected) {
					continue;
				}
				rows.push_back({ &info, std::move(effective) });
			}

			const bool allSelected = !rows.empty() && std::ranges::all_of(rows, [&](const Row& r) { return state.selectedKeys.contains(r.info->key); });

			ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.4f);
			ImGui::InputTextWithHint("##etsearch", T(TKEY("search_hint"), "Search path / shape"), state.search, sizeof(state.search));
			ImGui::SameLine();
			{
				Util::DisableGuard disable(rows.empty());
				if (Util::Button(allSelected ? T(TKEY("unselect_all"), "Unselect All") : T(TKEY("select_all"), "Select All"))) {
					if (allSelected) {
						for (const auto& row : rows) {
							state.selectedKeys.erase(row.info->key);
						}
						if (!state.selectedKeys.contains(state.selectedKey)) {
							state.selectedKey = state.selectedKeys.empty() ? std::string{} : *state.selectedKeys.begin();
						}
					} else {
						for (const auto& row : rows) {
							state.selectedKeys.insert(row.info->key);
						}
						if (state.selectedKey.empty()) {
							state.selectedKey = rows.front().info->key;
						}
					}
				}
			}
			ImGui::SameLine();
			ImGui::Checkbox(T(TKEY("highlight_selected"), "Highlight selected"), &state.highlight);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("highlight_selected_tooltip"), "Tint the selected mesh magenta in the scene to identify it."));
			}

			for (size_t i = 0; i < state.categoryShown.size(); ++i) {
				if (i > 0) {
					ImGui::SameLine();
				}
				ImGui::PushID(static_cast<int>(i));
				ImGui::Checkbox(CategoryLabel(static_cast<Category>(i)), &state.categoryShown[i]);
				ImGui::PopID();
			}

			std::vector<std::string> presetNames;
			{
				std::shared_lock lock(g_mutex);
				presetNames.reserve(g_presets.size());
				for (const auto& [name, params] : g_presets) {
					presetNames.push_back(name);
				}
			}

			const float tableHeight = ImGui::GetTextLineHeightWithSpacing() * 12.0f;
			if (ImGui::BeginTable("##etmeshes", 4, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_Resizable, ImVec2(0.0f, tableHeight))) {
				ImGui::TableSetupScrollFreeze(0, 1);
				ImGui::TableSetupColumn("##etselcol", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize, ImGui::GetFrameHeight() + 4.0f);
				ImGui::TableSetupColumn(T(TKEY("col_shape"), "Shape"));
				ImGui::TableSetupColumn(T(TKEY("col_nif"), "NIF"));
				ImGui::TableSetupColumn(T(TKEY("col_preset"), "Preset"));
				ImGui::TableHeadersRow();
				const bool ctrlDown = ImGui::GetIO().KeyCtrl;
				for (const auto& row : rows) {
					ImGui::TableNextRow();
					ImGui::PushID(row.info->key.c_str());

					ImGui::TableSetColumnIndex(0);
					bool checked = state.selectedKeys.contains(row.info->key);
					if (ImGui::Checkbox("##sel", &checked)) {
						if (checked) {
							state.selectedKeys.insert(row.info->key);
							state.selectedKey = row.info->key;
						} else {
							state.selectedKeys.erase(row.info->key);
							if (state.selectedKey == row.info->key) {
								state.selectedKey = state.selectedKeys.empty() ? std::string{} : *state.selectedKeys.begin();
							}
						}
					}

					ImGui::TableSetColumnIndex(1);
					const bool isSelected = state.selectedKeys.contains(row.info->key);
					if (ImGui::Selectable((row.info->shapeName + "##row").c_str(), isSelected, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap)) {
						if (ctrlDown) {
							if (isSelected) {
								state.selectedKeys.erase(row.info->key);
								if (state.selectedKey == row.info->key) {
									state.selectedKey = state.selectedKeys.empty() ? std::string{} : *state.selectedKeys.begin();
								}
							} else {
								state.selectedKeys.insert(row.info->key);
								state.selectedKey = row.info->key;
							}
						} else {
							state.selectedKeys.clear();
							state.selectedKeys.insert(row.info->key);
							state.selectedKey = row.info->key;
						}
					}
					ImGui::TableSetColumnIndex(2);
					ImGui::TextUnformatted(row.info->nifPath.c_str());

					ImGui::TableSetColumnIndex(3);
					auto ov = GetOverride(row.info->key);
					std::string preview;
					switch (ov.mode) {
					case Mode::Automatic:
						if (row.info->nifModel != 0) {
							preview = row.info->nifModel < ExtendedTranslucency::MaterialModel::Count ?
							              std::string(T(TKEY("auto_rule_nif"), "NIF")) :
							              std::string(T(TKEY("auto_rule_nif_disabled"), "Disabled (NIF)"));
						} else {
							preview = T(TKEY("mode_automatic"), "Automatic");
						}
						break;
					case Mode::Default:
						preview = T(TKEY("mode_default"), "Use Default");
						break;
					case Mode::Disabled:
						preview = T(TKEY("mode_disabled"), "Disable");
						break;
					case Mode::Preset:
						preview = ov.preset;
						break;
					case Mode::Custom:
						preview = T(TKEY("mode_custom"), "Custom");
						break;
					}
					ImGui::SetNextItemWidth(-FLT_MIN);
					if (ImGui::BeginCombo("##presetcombo", preview.c_str())) {
						auto applyToTargets = [&](Mode a_mode, const std::string& a_preset) {
							const bool multiEdit = isSelected && state.selectedKeys.size() > 1;
							if (multiEdit) {
								for (const auto& target : rows) {
									if (state.selectedKeys.contains(target.info->key)) {
										if (a_mode == Mode::Custom && GetOverride(target.info->key).mode == Mode::Custom) {
											continue;
										}
										ApplyModeToKey(target.info->key, a_mode, a_preset);
									}
								}
							} else {
								if (a_mode == Mode::Custom && ov.mode == Mode::Custom) {
									return;
								}
								ApplyModeToKey(row.info->key, a_mode, a_preset);
							}
						};

						if (ImGui::Selectable(T(TKEY("mode_automatic"), "Automatic"), ov.mode == Mode::Automatic)) {
							applyToTargets(Mode::Automatic, {});
						}
						if (ImGui::Selectable(T(TKEY("mode_default"), "Use Default"), ov.mode == Mode::Default)) {
							applyToTargets(Mode::Default, {});
						}
						if (ImGui::Selectable(T(TKEY("mode_disabled"), "Disable"), ov.mode == Mode::Disabled)) {
							applyToTargets(Mode::Disabled, {});
						}
						if (!presetNames.empty()) {
							ImGui::Separator();
							for (const auto& name : presetNames) {
								if (ImGui::Selectable(name.c_str(), ov.mode == Mode::Preset && ov.preset == name)) {
									applyToTargets(Mode::Preset, name);
								}
							}
						}
						ImGui::Separator();
						if (ImGui::Selectable(T(TKEY("combo_new_preset"), "New Preset..."), false)) {
							const auto& defaults = globals::features::extendedTranslucency.settings;
							const std::string baseName = row.info->shapeName.empty() ? T(TKEY("preset_default_name"), "New Preset") : row.info->shapeName;
							const auto created = AddPreset(baseName, static_cast<const Params&>(defaults));
							applyToTargets(Mode::Preset, created);
							OpenParamsPopup(PopupTarget::Preset, created, created);
						}
						if (ImGui::Selectable(T(TKEY("mode_custom"), "Custom"), ov.mode == Mode::Custom)) {
							applyToTargets(Mode::Custom, {});
							OpenParamsPopup(PopupTarget::MeshCustom, row.info->key, row.info->shapeName.empty() ? row.info->key : row.info->shapeName);
						}
						ImGui::EndCombo();
					}

					ImGui::PopID();
				}
				ImGui::EndTable();
			}

			// Scene highlight for the active selected row
			if (!state.selectedKey.empty() && state.highlight) {
				g_highlightHash = HashKey(state.selectedKey);
			} else {
				g_highlightHash = 0;
			}
		}
	}

	// --- Public API ----------------------------------------------------------------------------------

	MeshInfo Describe(RE::BSGeometry* a_geometry)
	{
		MeshInfo info;
		if (!a_geometry) {
			return info;
		}
		info.geometry = a_geometry;
		info.shapeName = a_geometry->name.c_str() ? a_geometry->name.c_str() : "";
		info.skinned = a_geometry->GetGeometryRuntimeData().skinInstance != nullptr;

		RE::Actor* actor = nullptr;
		RE::TESObjectREFR* worldRef = nullptr;
		bool isHead = false;
		for (auto* object = static_cast<RE::NiAVObject*>(a_geometry); object; object = object->parent) {
			if (netimmerse_cast<RE::BSFaceGenNiNode*>(object)) {
				isHead = true;
			}
			if (auto* owner = object->GetUserData()) {
				if (auto* asActor = owner->As<RE::Actor>()) {
					actor = asActor;
				} else if (!worldRef) {
					worldRef = owner;
				}
				break;
			}
		}

		std::string path;
		if (actor) {
			info.owner = ReferenceName(actor);
			info.category = isHead ? Category::HeadHair : Category::ActorOther;
			if (isHead) {
				path = "(head)";
			} else {
				const auto* npc = actor->GetActorBase();
				const auto sex = npc ? npc->GetSex() : RE::SEX::kMale;
				for (const bool firstPerson : { false, true }) {
					if (firstPerson && actor != RE::PlayerCharacter::GetSingleton()) {
						break;
					}
					const auto& biped = actor->GetBiped(firstPerson);
					if (!biped) {
						continue;
					}
					bool found = false;
					for (uint32_t slot = 0; slot < RE::BIPED_OBJECTS::kTotal && !found; ++slot) {
						const auto& object = biped->objects[slot];
						if (!object.partClone || !Within(a_geometry, object.partClone.get())) {
							continue;
						}
						found = true;
						if (object.item) {
							if (const char* name = object.item->GetName(); name && *name) {
								info.item = name;
							}
							info.category = object.item->GetFormType() == RE::FormType::Weapon ? Category::Weapon : Category::Armor;
						}
						const RE::TESModel* model = nullptr;
						if (object.addon) {
							const size_t index = sex == RE::SEX::kFemale ? 1 : 0;
							const auto hasModel = [](const RE::TESModel* a_model) { return a_model->GetModel() && *a_model->GetModel(); };
							model = &object.addon->bipedModels[index];
							if (firstPerson && hasModel(&object.addon->bipedModel1stPersons[index])) {
								model = &object.addon->bipedModel1stPersons[index];
							}
							if (!hasModel(model)) {
								model = &object.addon->bipedModels[1 - index];
							}
						} else if (object.item) {
							model = object.item->As<RE::TESModel>();
						}
						if (model) {
							path = NormalizePath(model->GetModel());
						}
					}
					if (found) {
						break;
					}
				}
				if (path.empty()) {
					path = "(actor)";
				}
			}
		} else if (worldRef) {
			info.owner = ReferenceName(worldRef);
			info.category = Category::World;
			auto* base = worldRef->GetBaseObject();
			auto* model = base ? base->As<RE::TESModel>() : nullptr;
			path = NormalizePath(model ? model->GetModel() : nullptr);
		}
		if (path.empty()) {
			path = "?";
		}
		info.nifPath = path;
		info.key = path + MeshKeySeparator() + info.shapeName;
		return info;
	}

	LookupResult Lookup(RE::BSGeometry* a_geometry)
	{
		if (!a_geometry || (!g_hasOverrides.load(std::memory_order_relaxed) && g_highlightHash.load(std::memory_order_relaxed) == 0)) {
			return {};
		}
		const void* name = a_geometry->name.c_str();
		const auto* rendererData = a_geometry->GetGeometryRuntimeData().rendererData;
		const void* vertexBuffer = rendererData ? static_cast<const void*>(rendererData->vertexBuffer) : nullptr;
		const auto generation = g_generation.load(std::memory_order_acquire);
		const auto highlightHash = g_highlightHash.load(std::memory_order_relaxed);

		std::string knownKey;
		size_t knownHash = 0;
		{
			std::shared_lock lock(g_mutex);
			if (const auto it = g_cache.find(a_geometry); it != g_cache.end() && it->second.name == name && it->second.vertexBuffer == vertexBuffer) {
				if (it->second.generation == generation) {
					auto result = it->second.result;
					result.highlight = highlightHash != 0 && it->second.keyHash == highlightHash;
					return result;
				}
				knownKey = it->second.key;
				knownHash = it->second.keyHash;
			}
		}

		if (knownKey.empty()) {
			knownKey = Describe(a_geometry).key;
			knownHash = HashKey(knownKey);
		}

		std::unique_lock lock(g_mutex);
		if (g_cache.size() > kMaxCacheEntries) {
			g_cache.clear();
		}
		CacheEntry entry;
		entry.generation = g_generation.load(std::memory_order_acquire);
		entry.name = name;
		entry.vertexBuffer = vertexBuffer;
		entry.keyHash = knownHash;
		entry.key = std::move(knownKey);
		entry.result = ResolveKeyLocked(entry.key);
		auto result = entry.result;
		result.highlight = highlightHash != 0 && entry.keyHash == highlightHash;
		g_cache[a_geometry] = std::move(entry);
		return result;
	}

	void Record(RE::BSGeometry* a_geometry, bool a_additive, uint32_t a_nifModel)
	{
		if (!a_geometry || g_captureFrames.load(std::memory_order_relaxed) <= 0) {
			return;
		}
		auto info = Describe(a_geometry);
		info.additive = a_additive;
		info.nifModel = a_nifModel;
		if (a_additive) {
			info.category = Category::Effect;
		}
		std::scoped_lock lock(g_captureMutex);
		if (g_records.size() >= kMaxRecords || !g_recordedKeys.insert(info.key).second) {
			return;
		}
		g_records.push_back(std::move(info));
	}

	void OnFrame()
	{
		if (const auto frames = g_captureFrames.load(); frames > 0) {
			g_captureFrames = frames - 1;
		}
		if (const auto saveFrames = g_autoSaveFrames.load(std::memory_order_relaxed); saveFrames > 0) {
			if (saveFrames == 1) {
				g_autoSaveFrames.store(0, std::memory_order_relaxed);
				if (g_autoSave.load(std::memory_order_relaxed) && IsDirty()) {
					Save();
				}
			} else {
				g_autoSaveFrames.store(saveFrames - 1, std::memory_order_relaxed);
			}
		}
	}

	void ClearCaches()
	{
		{
			std::unique_lock lock(g_mutex);
			g_cache.clear();
		}
		std::scoped_lock lock(g_captureMutex);
		for (auto& info : g_records) {
			info.geometry = nullptr;
		}
	}

	bool IsDirty()
	{
		std::shared_lock lock(g_mutex);
		return g_dirty;
	}

	void Load()
	{
		std::map<std::string, Params> presets;
		std::map<std::string, MeshOverride> overrides;
		bool autoSave = true;
		try {
			std::ifstream input(kFilePath, std::ios::binary);
			if (input) {
				const auto root = json::parse(input, nullptr, true, true);
				autoSave = root.value("AutoSave", true);
				if (const auto it = root.find("Presets"); it != root.end() && it->is_object()) {
					for (const auto& [name, value] : it->items()) {
						if (!name.empty() && value.is_object()) {
							presets[name] = ParseParams(value);
						}
					}
				}
				if (const auto it = root.find("Meshes"); it != root.end() && it->is_object()) {
					for (const auto& [key, value] : it->items()) {
						if (!value.is_object()) {
							continue;
						}
						MeshOverride ov;
						ov.mode = ParseMode(value.value("Mode", std::string("Automatic")));
						ov.preset = value.value("Preset", std::string());
						if (const auto params = value.find("Params"); params != value.end() && params->is_object()) {
							ov.custom = ParseParams(*params);
						}
						if (ov.mode != Mode::Automatic) {
							overrides[key] = std::move(ov);
						}
					}
				}
			}
		} catch (const std::exception& e) {
			logger::warn("[ExtendedTranslucency] Failed to read {}: {}", kFilePath, e.what());
			presets.clear();
			overrides.clear();
		}
		std::unique_lock lock(g_mutex);
		g_presets = std::move(presets);
		g_overrides = std::move(overrides);
		g_autoSave.store(autoSave, std::memory_order_relaxed);
		g_autoSaveFrames.store(0, std::memory_order_relaxed);
		g_dirty = false;
		g_hasOverrides = !g_overrides.empty();
		++g_generation;
	}

	bool Save()
	{
		json root;
		root["Version"] = kFormatVersion;
		root["AutoSave"] = g_autoSave.load(std::memory_order_relaxed);
		{
			std::shared_lock lock(g_mutex);
			auto& presets = root["Presets"] = json::object();
			for (const auto& [name, params] : g_presets) {
				presets[name] = params;
			}
			auto& meshes = root["Meshes"] = json::object();
			for (const auto& [key, ov] : g_overrides) {
				json entry;
				entry["Mode"] = ModeName(ov.mode);
				if (ov.mode == Mode::Preset) {
					entry["Preset"] = ov.preset;
				} else if (ov.mode == Mode::Custom) {
					entry["Params"] = ov.custom;
				}
				meshes[key] = std::move(entry);
			}
		}
		try {
			const std::filesystem::path path(kFilePath);
			std::filesystem::create_directories(path.parent_path());
			std::ofstream output(path, std::ios::binary | std::ios::trunc);
			if (!output) {
				logger::warn("[ExtendedTranslucency] Cannot open {} for writing", kFilePath);
				return false;
			}
			output << root.dump(2) << '\n';
			if (!output) {
				return false;
			}
		} catch (const std::exception& e) {
			logger::warn("[ExtendedTranslucency] Failed to write {}: {}", kFilePath, e.what());
			return false;
		}
		std::unique_lock lock(g_mutex);
		g_dirty = false;
		return true;
	}

	void DrawUI()
	{
		if (ImGui::CollapsingHeader(T(TKEY("presets_header"), "Presets"))) {
			ImGui::PushID("ETPresets");
			DrawPresetsUI();
			ImGui::PopID();
		}
		static bool wasBrowserOpen = false;
		const bool browserOpen = ImGui::CollapsingHeader(T(TKEY("mesh_browser_header"), "Scene Meshes"), ImGuiTreeNodeFlags_DefaultOpen);
		if (browserOpen && !wasBrowserOpen) {
			TriggerCapture();
		}
		wasBrowserOpen = browserOpen;
		if (browserOpen) {
			ImGui::PushID("ETBrowser");
			DrawBrowserUI();
			ImGui::PopID();
		} else {
			g_highlightHash = 0;
		}
		DrawParamsEditorPopup();
	}
}

#undef I18N_KEY_PREFIX
