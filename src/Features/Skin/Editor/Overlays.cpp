#include "Features/Skin.h"

#include "CSEditor/Browser/BrowserWidgets.h"
#include "IconsTabler.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "PlayerLayers.h"
#include "Utils/UI.h"

#include <cmath>
#include <imgui_stdlib.h>

using namespace SkinMaterials;
using namespace SkinEditor;

namespace
{
	bool UnitSlider(const char* label, float& value)
	{
		if (!ImGui::SliderFloat(label, &value, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp))
			return false;
		value = std::round(value * 100.0f) / 100.0f;
		return true;
	}

	bool LayerSource(Overlay& a_layer, SkinEditor::ResourceBrowser& a_browser, SkinEditor::OverlayBrowser& a_overlays, const auto& a_open)
	{
		auto path = a_layer.source;
		ImGui::SetNextItemWidth(std::max(ImGui::GetFontSize() * 4, ImGui::GetContentRegionAvail().x - Util::IconButtonSize() - ImGui::GetStyle().ItemSpacing.x));
		const bool entered = ImGui::InputText("##path", &path, ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue);
		Util::AddTooltip(a_layer.source.c_str());
		ImGui::SameLine();
		if (Util::IconButton("##pick", Icons::TI(ICON_TI_FOLDER_OPEN), T("feature.skin.choose_dds_tooltip", "Choose a DDS from the game's Data folder")))
			a_open(a_layer.source);
		const auto replacement = ResourceBrowserPopup(a_browser, ".dds", &a_overlays);
		if (!entered && !replacement)
			return false;
		const auto source = NormalizeTexturePath(replacement.value_or(path));
		if (source.empty() || source == a_layer.source)
			return false;
		a_layer.source = source;
		return true;
	}

	bool LayerControls(Overlay& a_layer, bool& a_dragging, const auto& a_source)
	{
		const char* labels[] = { T("feature.skin.overlay_source", "Source"), T("feature.skin.overlay_color", "Color"),
			T("feature.skin.overlay_opacity", "Opacity"), T("feature.skin.overlay_roughness", "Roughness"), T("feature.skin.overlay_metallic", "Metallic") };
		BrowserUI::RowShadeScope shade;
		if (!ImGui::BeginTable("##overlay_properties", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg))
			return false;
		const SKSE::stl::scope_exit endTable([]() noexcept { ImGui::EndTable(); });
		float width = 0;
		for (const auto label : labels)
			width = std::max(width, ImGui::CalcTextSize(label).x);
		ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, width + ImGui::GetStyle().CellPadding.x * 2);
		ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);
		const auto row = [&](size_t i) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(labels[i]);
			ImGui::TableNextColumn();
			ImGui::SetNextItemWidth(-FLT_MIN);
		};
		row(0);
		bool changed = a_source();
		row(1);
		changed |= Util::ColorEdit3("##color", a_layer.color.data());
		a_dragging |= ImGui::IsItemActive();
		row(2);
		changed |= UnitSlider("##opacity", a_layer.opacity);
		a_dragging |= ImGui::IsItemActive();
		row(3);
		changed |= UnitSlider("##roughness", a_layer.roughness);
		a_dragging |= ImGui::IsItemActive();
		row(4);
		changed |= UnitSlider("##metallic", a_layer.metallic);
		a_dragging |= ImGui::IsItemActive();
		return changed;
	}
}

void SkinEditor::DrawPlayerLayers(const PlayerLayers& a_layers, std::map<std::string, SkinMaterials::Overlay>& a_overrides)
{
	if (!ImGui::CollapsingHeader(T("feature.skin.player_layers", "Player layers"), ImGuiTreeNodeFlags_DefaultOpen))
		return;
	if (a_layers.empty()) {
		Util::Text::WrappedSecondary("%s", T("feature.skin.player_layers_empty", "No active RaceMenu overlays or FaceTint masks found."));
		return;
	}
	Util::Text::WrappedSecondary("%s", T("feature.skin.player_layers_help", "Override a layer on the player. Untick it to restore its original appearance."));
	for (const auto& layer : a_layers) {
		ImGui::PushID(layer.slot.c_str());
		auto edit = a_overrides.find(layer.slot);
		bool active = edit != a_overrides.end() && edit->second.source == layer.original.source;
		if (ImGui::Checkbox(T("feature.skin.player_layer_override", "Override"), &active)) {
			if (active)
				edit = a_overrides.insert_or_assign(layer.slot, layer.original).first;
			else
				a_overrides.erase(edit);
		}
		ImGui::SameLine();
		const auto& color = layer.original.color;
		ImGui::ColorButton("##original", { color[0], color[1], color[2], layer.original.opacity }, ImGuiColorEditFlags_NoDragDrop);
		ImGui::SameLine();
		const auto* kind = layer.tint ? T("feature.skin.player_face_tint", "FaceTint") : T("feature.skin.player_race_menu", "RaceMenu");
		ImGui::TextWrapped("%s  %s  %s", kind, layer.slot.c_str(), layer.tint ? FaceTintLabel(*layer.tint) : "");
		Util::AddTooltip(layer.original.source.c_str());
		const auto source = [&] {
			const auto& path = layer.original.source;
			Util::Text::Secondary("%s", path.c_str() + (path.rfind('/') + 1));
			Util::AddTooltip(path.c_str());
			return false;
		};
		if (active) {
			bool dragging = false;
			LayerControls(edit->second, dragging, source);
		} else {
			source();
		}
		ImGui::PopID();
	}
}

void Skin::DrawOverlays(Changes& a_changes, const SkinMaterials::Material& a_inherited)
{
	if (editor.layer == Layer::CharacterMaterial && editor.actor && editor.actor.get().get() == RE::PlayerCharacter::GetSingleton())
		DrawPlayerLayers(editor.playerLayers, editor.character.playerLayers);

	const bool shared = editor.layer == Layer::Material;
	if (editor.layer == Layer::CharacterAll || (shared && !editor.editSharedOverlays)) {
		Util::Text::WrappedSecondary("%s", T("feature.skin.overlay_scope", "Overlays follow one skin texture. Editing its shared material changes every character who uses it."));
		if (LayerAvailable(Layer::CharacterMaterial)) {
			if (Util::Button(LayerLabel(Layer::CharacterMaterial)))
				editor.layer = Layer::CharacterMaterial;
			ImGui::SameLine();
		}
		if (Util::Button(T("feature.skin.overlay_edit_shared", "Edit shared material"))) {
			editor.layer = Layer::Material;
			editor.editSharedOverlays = true;
		}
		return;
	}

	if (shared) {
		const auto* local = LayerChanges(Layer::CharacterMaterial);
		if (local && local->overlays)
			Util::Text::WrappedWarning("%s", T("feature.skin.overlay_hidden", "This character has a separate overlay stack. Shared edits will not appear on them."));
	} else if (a_changes.overlays) {
		if (Util::Button(T("feature.skin.overlay_clear", "Clear"))) {
			a_changes.overlays.reset();
			return;
		}
		if (a_changes.overlays->empty()) {
			ImGui::SameLine();
			Util::Text::Secondary("%s", T("feature.skin.overlay_empty_override", "Shared overlays hidden"));
		}
	} else {
		Util::Text::WrappedSecondary("%s", T("feature.skin.overlay_inheritance", "Following the shared material. Editing creates a separate stack for this character."));
	}

	// Report only failures for the selected character's current material.
	for (const auto& surface : editor.surfaces) {
		const auto found = geometries.find(surface.geometry.get());
		if (found == geometries.end() || found->second.activeKey != editor.key)
			continue;
		const auto& overlay = found->second.overlays;
		if (overlay && !overlay->diagnostic.empty()) {
			Util::Text::WrappedError("%s", T("feature.skin.overlay_failed", "Some overlays could not be loaded. Check the DDS paths and formats, then reload skin resources."));
			Util::AddTooltip(overlay->diagnostic.c_str());
			break;
		}
	}

	auto layers = a_changes.overlays.value_or(a_inherited.overlays);
	auto& selected = editor.overlay;
	// DrawTextureList groups a texture by its first matching surface.
	const auto surface = std::ranges::find_if(editor.surfaces, [&](const auto& item) { return item.diffuseKey == editor.key || item.normalKey == editor.key; });
	const auto part = surface == editor.surfaces.end() ? SkinSurfaces::Part::Other : surface->description.part;
	const auto open = [&](const std::string& a_original) {
		editor.overlayBrowser.Open(editor.browser, part, a_original);
	};
	bool changed = false;
	// Support typed resource paths for archives as well as the loose-file browser.
	if (Util::LabeledButton("##overlay_browse", Icons::TI(ICON_TI_PLUS), T("feature.skin.overlay_add", "Add layer")))
		open({});
	ImGui::SameLine();
	std::string add;
	ImGui::SetNextItemWidth(-FLT_MIN);
	const bool typed = ImGui::InputTextWithHint("##overlay_add", T("feature.skin.overlay_add_hint", "Enter a DDS path and press Enter"), &add, ImGuiInputTextFlags_EnterReturnsTrue);
	const auto chosen = ResourceBrowserPopup(editor.browser, ".dds", &editor.overlayBrowser);
	if (chosen || (typed && !add.empty())) {
		const auto path = NormalizeTexturePath(chosen.value_or(add));
		if (!path.empty()) {
			selected = layers.size();
			layers.push_back({ path });
			changed = true;
		}
	}
	if (layers.empty())
		return;
	selected = std::min(selected, layers.size() - 1);
	ImGui::Spacing();
	if (ImGui::BeginListBox("##overlay_list", ImVec2(-FLT_MIN, ImGui::GetTextLineHeightWithSpacing() * 4.5f))) {
		for (size_t i = layers.size(); i-- > 0;) {
			const auto& layer = layers[i];
			const auto label = std::format("{}  {}{}", i + 1, layer.source.substr(layer.source.rfind('/') + 1),
				layer.enabled ? "" : T("feature.skin.overlay_disabled", " (disabled)"));
			if (ImGui::Selectable(label.c_str(), selected == i))
				selected = i;
			Util::AddTooltip(layer.source.c_str());
		}
		ImGui::EndListBox();
	}

	{
		Util::DisableGuard disabled(selected + 1 == layers.size());
		if (Util::IconButton("##overlay_up", Icons::TI(ICON_TI_CHEVRON_UP), T("feature.skin.overlay_up", "Move up"))) {
			std::swap(layers[selected], layers[selected + 1]);
			++selected;
			changed = true;
		}
	}
	ImGui::SameLine();
	{
		Util::DisableGuard disabled(selected == 0);
		if (Util::IconButton("##overlay_down", Icons::TI(ICON_TI_CHEVRON_DOWN), T("feature.skin.overlay_down", "Move down"))) {
			std::swap(layers[selected], layers[selected - 1]);
			--selected;
			changed = true;
		}
	}
	ImGui::SameLine();
	if (Util::IconButton("##overlay_copy", Icons::TI(ICON_TI_COPY), T("feature.skin.overlay_duplicate", "Duplicate layer"))) {
		auto copy = layers[selected];
		++selected;
		layers.insert(layers.begin() + selected, std::move(copy));
		changed = true;
	}
	ImGui::SameLine();
	if (Util::IconButton("##overlay_remove", Icons::TI(ICON_TI_TRASH), T("feature.skin.overlay_remove", "Remove layer"))) {
		layers.erase(layers.begin() + selected);
		changed = true;
	} else {
		auto& layer = layers[selected];
		ImGui::SameLine();
		changed |= ImGui::Checkbox(T("feature.skin.overlay_enabled", "Enabled"), &layer.enabled);
		bool dragging = false;
		changed |= LayerControls(layer, dragging, [&] { return LayerSource(layer, editor.browser, editor.overlayBrowser, open); });
		if (dragging) {
			editor.dragFrame = ImGui::GetFrameCount();
			editor.dragging = layers;
			std::erase_if(editor.dragging, [](const auto& item) { return !item.Active(); });
		}
	}

	if (changed) {
		if (shared && layers.empty())
			a_changes.overlays.reset();
		else
			a_changes.overlays = std::move(layers);
	}
}

void Skin::FinishOverlayFrame(bool a_closing)
{
	std::lock_guard lock(mutex);
	const int frame = ImGui::GetFrameCount();
	if (a_closing || editor.dragFrame != frame)
		editor.dragging.clear();
	auto& picker = editor.overlayBrowser;
	if (picker.lastDraw >= 0 && (a_closing || picker.lastDraw != frame))
		picker.Close();
}
