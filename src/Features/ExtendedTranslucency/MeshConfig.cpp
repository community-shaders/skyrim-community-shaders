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
#include "../../Util.h"

#define I18N_KEY_PREFIX "feature.extended_translucency."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedTranslucency::MaterialParams,
	AlphaMode,
	AlphaReduction,
	AlphaSoftness,
	AlphaStrength,
	ThreadThickness,
	StretchStrength,
	UseNormalMap,
	GlassIOR);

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

		const char* ModeLabel(Mode a_mode)
		{
			switch (a_mode) {
			case Mode::Default:
				return T(TKEY("mode_default"), "Use Default");
			case Mode::Disabled:
				return T(TKEY("mode_disabled"), "Disable");
			case Mode::Preset:
				return T(TKEY("mode_preset"), "Preset");
			case Mode::Custom:
				return T(TKEY("mode_custom"), "Custom");
			default:
				return T(TKEY("mode_automatic"), "Automatic");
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
				eff.label = T(TKEY("state_disabled"), "Disabled (override)");
				return eff;
			case LookupKind::UseDefault:
				eff.affected = defaults.AlphaMode != ExtendedTranslucency::MaterialModel::Disabled;
				eff.label = T(TKEY("state_default_override"), "Default (override)");
				return eff;
			case LookupKind::Params:
				eff.affected = lookup.params.AlphaMode != ExtendedTranslucency::MaterialModel::Disabled;
				eff.label = T(TKEY("state_params_override"), "Override");
				return eff;
			default:
				break;
			}
			if (a_info.nifModel != 0) {
				eff.affected = a_info.nifModel < ExtendedTranslucency::MaterialModel::Count;
				eff.label = T(TKEY("state_nif"), "NIF extra data");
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

		bool PresetCombo(const char* a_label, std::string& a_selected)
		{
			bool changed = false;
			std::vector<std::string> names;
			{
				std::shared_lock lock(g_mutex);
				for (const auto& [name, params] : g_presets) {
					names.push_back(name);
				}
			}
			const char* preview = a_selected.empty() ? T(TKEY("preset_none"), "(none)") : a_selected.c_str();
			if (ImGui::BeginCombo(a_label, preview)) {
				for (const auto& name : names) {
					if (ImGui::Selectable(name.c_str(), name == a_selected)) {
						a_selected = name;
						changed = true;
					}
				}
				ImGui::EndCombo();
			}
			return changed;
		}

		void DrawPresetsUI()
		{
			static std::string selected;
			std::vector<std::string> names;
			{
				std::shared_lock lock(g_mutex);
				for (const auto& [name, params] : g_presets) {
					names.push_back(name);
				}
			}
			if (!selected.empty() && std::ranges::find(names, selected) == names.end()) {
				selected.clear();
			}
			if (selected.empty() && !names.empty()) {
				selected = names.front();
			}

			if (PresetCombo(T(TKEY("preset_select"), "Preset"), selected)) {
				// selection changed
			}
			ImGui::SameLine();
			if (ImGui::Button(T(TKEY("preset_new"), "New"))) {
				const auto& defaults = globals::features::extendedTranslucency.settings;
				selected = AddPreset(T(TKEY("preset_default_name"), "New Preset"), static_cast<const Params&>(defaults));
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_new_tooltip"), "Create a preset from the current default settings."));
			}
			if (selected.empty()) {
				ImGui::TextDisabled("%s", T(TKEY("preset_empty"), "No presets yet. Presets are shared parameter sets: editing one changes every mesh that uses it."));
				return;
			}

			ImGui::SameLine();
			if (ImGui::Button(T(TKEY("preset_duplicate"), "Duplicate"))) {
				Params copy;
				{
					std::shared_lock lock(g_mutex);
					copy = g_presets[selected];
				}
				selected = AddPreset(selected + " " + T(TKEY("preset_copy_suffix"), "Copy"), copy);
			}
			ImGui::SameLine();
			if (ImGui::Button(T(TKEY("preset_delete"), "Delete"))) {
				DeletePreset(selected);
				selected.clear();
				return;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_delete_tooltip"), "Delete this preset. Meshes using it return to Automatic."));
			}

			static std::string nameBuffer;
			static std::string nameFor;
			if (nameFor != selected) {
				nameBuffer = selected;
				nameFor = selected;
			}
			char buffer[128];
			std::snprintf(buffer, sizeof(buffer), "%s", nameBuffer.c_str());
			if (ImGui::InputText(T(TKEY("preset_name"), "Name"), buffer, sizeof(buffer))) {
				nameBuffer = buffer;
			}
			if (ImGui::IsItemDeactivatedAfterEdit()) {
				selected = RenamePreset(selected, nameBuffer);
				nameFor = selected;
				nameBuffer = selected;
			}

			size_t uses = 0;
			Params params;
			{
				std::shared_lock lock(g_mutex);
				uses = PresetUseCountLocked(selected);
				params = g_presets[selected];
			}
			ImGui::TextDisabled(T(TKEY("preset_used_by"), "Used by %zu mesh(es)"), uses);

			ImGui::PushID("PresetParams");
			if (ExtendedTranslucency::DrawMaterialParamsEditor(params)) {
				SetPresetParams(selected, params);
			}
			ImGui::PopID();
		}

		struct BrowserState
		{
			std::array<bool, static_cast<size_t>(Category::Count)> categoryShown{};
			char search[128]{};
			bool onlyAffected = false;
			bool initialised = false;
			std::string selectedKey;
			bool highlight = true;
			int bulkMode = static_cast<int>(Mode::Default);
			std::string bulkPreset;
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

		void DrawSelectedMeshEditor(const MeshInfo& a_info)
		{
			ImGui::Separator();
			ImGui::TextWrapped("%s: %s", T(TKEY("mesh_selected"), "Selected"), a_info.key.c_str());
			ImGui::PushID(a_info.key.c_str());

			auto current = GetOverride(a_info.key);
			int mode = static_cast<int>(current.mode);
			bool modeChanged = false;
			constexpr std::array modes{ Mode::Automatic, Mode::Default, Mode::Disabled, Mode::Preset, Mode::Custom };
			for (size_t i = 0; i < modes.size(); ++i) {
				if (i > 0) {
					ImGui::SameLine();
				}
				if (ImGui::RadioButton(ModeLabel(modes[i]), &mode, static_cast<int>(modes[i]))) {
					modeChanged = true;
				}
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("mode_tooltip"),
									  "Automatic: NIF extra data, otherwise the default material (with its filters).\n"
									  "Use Default: always apply the current default settings.\n"
									  "Disable: never apply the effect.\n"
									  "Preset: use a shared preset.\n"
									  "Custom: parameters stored for this mesh only."));
			}
			if (modeChanged) {
				std::string preset = current.preset;
				if (static_cast<Mode>(mode) == Mode::Preset && preset.empty()) {
					std::shared_lock lock(g_mutex);
					if (!g_presets.empty()) {
						preset = g_presets.begin()->first;
					}
				}
				ApplyModeToKey(a_info.key, static_cast<Mode>(mode), preset);
				current = GetOverride(a_info.key);
			}

			if (current.mode == Mode::Preset) {
				std::string preset = current.preset;
				if (PresetCombo(T(TKEY("preset_select"), "Preset"), preset)) {
					current.preset = preset;
					SetOverride(a_info.key, current);
				}
			} else if (current.mode == Mode::Custom) {
				if (ExtendedTranslucency::DrawMaterialParamsEditor(current.custom)) {
					SetOverride(a_info.key, current);
				}
				if (ImGui::Button(T(TKEY("mesh_save_as_preset"), "Save as Preset"))) {
					const auto name = AddPreset(a_info.shapeName, current.custom);
					MeshOverride ov;
					ov.mode = Mode::Preset;
					ov.preset = name;
					SetOverride(a_info.key, ov);
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("mesh_save_as_preset_tooltip"), "Turn these parameters into a named preset that other meshes can share."));
				}
			}
			ImGui::PopID();
		}

		void DrawBrowserUI()
		{
			static BrowserState state;
			if (!state.initialised) {
				state.categoryShown.fill(true);
				state.initialised = true;
			}

			const bool capturing = g_captureFrames.load() > 0;
			if (ImGui::Button(capturing ? T(TKEY("capture_running"), "Capturing...") : T(TKEY("capture_scene"), "Capture Scene"))) {
				{
					std::scoped_lock lock(g_captureMutex);
					g_records.clear();
					g_recordedKeys.clear();
				}
				g_captureFrames = kCaptureFrames;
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
			if (IsDirty()) {
				ImGui::SameLine();
				ImGui::TextDisabled("%s", T(TKEY("unsaved_changes"), "(unsaved changes)"));
			}

			auto records = SnapshotRecords();
			ImGui::TextDisabled(T(TKEY("capture_count"), "%zu mesh(es) captured"), records.size());

			ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.4f);
			ImGui::InputTextWithHint("##etsearch", T(TKEY("search_hint"), "Search path / shape / owner"), state.search, sizeof(state.search));
			ImGui::SameLine();
			ImGui::Checkbox(T(TKEY("only_affected"), "Only affected"), &state.onlyAffected);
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
				if (state.onlyAffected && !effective.affected) {
					continue;
				}
				rows.push_back({ &info, std::move(effective) });
			}

			const float tableHeight = ImGui::GetTextLineHeightWithSpacing() * 12.0f;
			if (ImGui::BeginTable("##etmeshes", 5, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_Resizable, ImVec2(0.0f, tableHeight))) {
				ImGui::TableSetupScrollFreeze(0, 1);
				ImGui::TableSetupColumn(T(TKEY("col_shape"), "Shape"));
				ImGui::TableSetupColumn(T(TKEY("col_nif"), "NIF"));
				ImGui::TableSetupColumn(T(TKEY("col_owner"), "Owner / Item"));
				ImGui::TableSetupColumn(T(TKEY("col_category"), "Category"));
				ImGui::TableSetupColumn(T(TKEY("col_state"), "State"));
				ImGui::TableHeadersRow();
				for (const auto& row : rows) {
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					const bool isSelected = row.info->key == state.selectedKey;
					if (ImGui::Selectable((row.info->shapeName + "##" + row.info->key).c_str(), isSelected, ImGuiSelectableFlags_SpanAllColumns)) {
						state.selectedKey = row.info->key;
					}
					ImGui::TableSetColumnIndex(1);
					ImGui::TextUnformatted(row.info->nifPath.c_str());
					ImGui::TableSetColumnIndex(2);
					const std::string ownerText = row.info->item.empty() ? row.info->owner : (row.info->owner.empty() ? row.info->item : row.info->owner + " / " + row.info->item);
					ImGui::TextUnformatted(ownerText.c_str());
					ImGui::TableSetColumnIndex(3);
					ImGui::TextUnformatted(CategoryLabel(row.info->category));
					ImGui::TableSetColumnIndex(4);
					ImGui::TextUnformatted(row.effective.label.c_str());
				}
				ImGui::EndTable();
			}

			// Bulk actions on the filtered list
			if (!rows.empty()) {
				ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
				constexpr std::array bulkModes{ Mode::Automatic, Mode::Default, Mode::Disabled, Mode::Preset };
				const auto bulkIndex = static_cast<size_t>(std::clamp(state.bulkMode, 0, 3));
				if (ImGui::BeginCombo("##etbulk", ModeLabel(bulkModes[bulkIndex]))) {
					for (size_t i = 0; i < bulkModes.size(); ++i) {
						if (ImGui::Selectable(ModeLabel(bulkModes[i]), i == bulkIndex)) {
							state.bulkMode = static_cast<int>(i);
						}
					}
					ImGui::EndCombo();
				}
				if (bulkModes[bulkIndex] == Mode::Preset) {
					ImGui::SameLine();
					ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
					PresetCombo("##etbulkpreset", state.bulkPreset);
				}
				ImGui::SameLine();
				char bulkLabel[96];
				std::snprintf(bulkLabel, sizeof(bulkLabel), T(TKEY("bulk_apply"), "Apply to %zu listed"), rows.size());
				if (ImGui::Button(bulkLabel)) {
					for (const auto& row : rows) {
						ApplyModeToKey(row.info->key, bulkModes[bulkIndex], state.bulkPreset);
					}
				}
			}

			// Selected mesh editor + scene highlight
			const MeshInfo* selected = nullptr;
			for (const auto& info : records) {
				if (info.key == state.selectedKey) {
					selected = &info;
					break;
				}
			}
			if (selected) {
				DrawSelectedMeshEditor(*selected);
				g_highlightHash = state.highlight ? HashKey(selected->key) : 0;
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
		try {
			std::ifstream input(kFilePath, std::ios::binary);
			if (input) {
				const auto root = json::parse(input, nullptr, true, true);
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
		g_dirty = false;
		g_hasOverrides = !g_overrides.empty();
		++g_generation;
	}

	bool Save()
	{
		json root;
		root["Version"] = kFormatVersion;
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
		if (ImGui::CollapsingHeader(T(TKEY("mesh_browser_header"), "Scene Meshes"), ImGuiTreeNodeFlags_DefaultOpen)) {
			ImGui::PushID("ETBrowser");
			DrawBrowserUI();
			ImGui::PopID();
		} else {
			g_highlightHash = 0;
		}
	}
}

#undef I18N_KEY_PREFIX
