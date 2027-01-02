#include "TruePBR.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix.h"

#include "Features/ExtendedMaterials.h"

#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"

#include "I18n/I18n.h"
#include "RenderGraph/FileTexture.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugSection.h"
#include "Utils/EditorIDCache.h"
#include "Utils/GameThread.h"

#define I18N_KEY_PREFIX "feature.true_pbr."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	GlintParameters,
	enabled,
	screenSpaceScale,
	logMicrofacetDensity,
	microfacetRoughness,
	densityRandomization);

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TruePBR::PBRTextureSetData,
	roughnessScale,
	displacementScale,
	specularLevel,
	subsurfaceColor,
	subsurfaceOpacity,
	subsurfaceBalance,
	thinSurface,
	foliage,
	thinSurfaceSpecularWeight,
	thinSurfaceBackSpecularWeight,
	thinSurfaceBackRoughnessScale,
	coatColor,
	coatStrength,
	coatRoughness,
	coatSpecularLevel,
	innerLayerDisplacementOffset,
	fuzzColor,
	fuzzWeight,
	fuzzRoughness,
	fuzzRoughnessTexture,
	glintParameters);

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TruePBR::PBRMaterialObjectData,
	baseColorScale,
	roughness,
	specularLevel,
	glintParameters);

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TruePBR::Settings,
	VertexAOStrength,
	EnableMicroShadows,
	MicroShadowStrength);

namespace PNState
{
	/** @brief Feeds every .json in rootPath, sorted by name, to recordReader keyed by its file stem (the editor ID). */
	void ReadPBRRecordConfigs(const std::string& rootPath, std::function<bool(const std::string&, const json&)> recordReader, bool enableVerboseJsonLogging)
	{
		std::error_code ec;
		const bool rootExists = std::filesystem::exists(rootPath, ec);
		if (ec) {
			logger::error("[TruePBR] could not access {}: {}", rootPath, ec.message());
			return;
		}
		if (rootExists) {
			// clib_util's get_configs narrows every name with path::string(), which throws on a name outside the
			// system code page and loses the whole folder. Skip only that file: its stem can't match an editor ID.
			std::vector<std::string> configs;
			for (std::filesystem::directory_iterator it(rootPath, ec), end; !ec && it != end; it.increment(ec)) {
				const auto& path = it->path();
				if (path.extension() != ".json")
					continue;
				try {
					configs.push_back(path.string());
				} catch (const std::exception&) {
					// u8string() also throws, on a name that isn't valid UTF-16.
					try {
						logger::warn("[TruePBR] skipping {}: its name is outside the system code page", Util::PathHelpers::ToUtf8(path));
					} catch (const std::exception&) {
						logger::warn("[TruePBR] skipping a config whose name can't be converted to text");
					}
				}
			}
			if (ec)
				logger::error("[TruePBR] could not list {}: {}", rootPath, ec.message());
			std::ranges::sort(configs);

			if (configs.empty()) {
				logger::warn("[TruePBR] no .json files were found within the {} folder, aborting...", rootPath);
				return;
			}

			if (enableVerboseJsonLogging) {
				logger::info("[TruePBR] {} matching jsons found", configs.size());
			}

			bool anyFailed = false;
			for (auto& path : configs) {
				if (enableVerboseJsonLogging) {
					logger::info("[TruePBR] loading json : {}", path);
				}

				std::string error;
				const auto config = Util::FileHelpers::ReadJsonFile(path, "PBR record config", 0, &error);
				if (!config) {
					// The helper already logged parse failures; only a failed open is still unreported.
					if (error.empty())
						logger::error("[TruePBR] failed to read {}", path);
					anyFailed = true;
					continue;
				}

				const auto editorId = std::filesystem::path(path).stem().string();
				if (!recordReader(editorId, *config)) {
					anyFailed = true;
				}
			}

			if (!enableVerboseJsonLogging && !anyFailed) {
				logger::info("[TruePBR] All .jsons loaded successfully.");
			}
		}
	}

	void SavePBRRecordConfig(const std::string& rootPath, const std::string& editorId, const json& config)
	{
		Util::FileHelpers::WriteJsonAtomically(std::filesystem::path(rootPath) / (editorId + ".json"), config, 4, "PBR record config");
	}
}

void SetupPBRLandscapeTextureParameters(BSLightingShaderMaterialPBRLandscape& material, const TruePBR::PBRTextureSetData& textureSetData, uint32_t textureIndex);

void TruePBR::DrawSettings()
{
	if (ImGui::TreeNodeEx(T(TKEY("global_settings"), "Global Settings"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderFloat(T(TKEY("vertex_ao_strength"), "Vertex AO Strength"), &settings.VertexAOStrength, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);

		ImGui::Checkbox(T(TKEY("micro_shadows"), "Micro Shadows"), (bool*)&settings.EnableMicroShadows);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("micro_shadows_tooltip"), "Occludes direct light with the material's ambient occlusion map, adding contact shadowing to surface detail such as seams, rivets and fabric weave."));

		if (settings.EnableMicroShadows) {
			ImGui::SliderFloat(T(TKEY("micro_shadow_strength"), "Micro Shadow Strength"), &settings.MicroShadowStrength, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("micro_shadow_strength_tooltip"), "How strongly ambient occlusion darkens direct light."));
		}

		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx(T(TKEY("texture_set_settings"), "Texture Set Settings"), ImGuiTreeNodeFlags_DefaultOpen)) {
		if (Util::SearchableCombo(T(TKEY("texture_set"), "Texture Set"), selectedPbrTextureSetName, pbrTextureSets)) {
			selectedPbrTextureSet = &pbrTextureSets[selectedPbrTextureSetName];
		}

		if (selectedPbrTextureSet != nullptr) {
			bool wasEdited = false;
			if (ImGui::SliderFloat(T(TKEY("displacement_scale"), "Displacement Scale"), &selectedPbrTextureSet->displacementScale, 0.f, 3.f, "%.3f")) {
				wasEdited = true;
			}
			if (ImGui::SliderFloat(T(TKEY("roughness_scale"), "Roughness Scale"), &selectedPbrTextureSet->roughnessScale, 0.f, 3.f, "%.3f")) {
				wasEdited = true;
			}
			if (ImGui::SliderFloat(T(TKEY("specular_level"), "Specular Level"), &selectedPbrTextureSet->specularLevel, 0.f, 3.f, "%.3f")) {
				wasEdited = true;
			}
			if (ImGui::TreeNodeEx(T(TKEY("subsurface"), "Subsurface"))) {
				if (ImGui::ColorPicker3(T(TKEY("subsurface_color"), "Subsurface Color"), &selectedPbrTextureSet->subsurfaceColor.red)) {
					wasEdited = true;
				}
				if (ImGui::SliderFloat(T(TKEY("subsurface_opacity"), "Subsurface Opacity"), &selectedPbrTextureSet->subsurfaceOpacity, 0.f, 1.f, "%.3f")) {
					wasEdited = true;
				}
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("subsurface_opacity_tooltip"), "Controls subsurface thickness. For thin surfaces, including trees and grass, 0 allows full subsurface scattering and 1 blocks it. Multiplied by subsurface texture alpha; does not control mesh alpha transparency."));
				if (ImGui::SliderFloat(T(TKEY("subsurface_balance"), "Subsurface Balance"), &selectedPbrTextureSet->subsurfaceBalance, 0.f, 1.f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
					wasEdited = true;
				}
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("subsurface_balance_tooltip"), "For thin surfaces, including trees and grass, the share of subsurface light sent to the side facing away from the light, shining through; the lit side receives the rest. 0 keeps it on the lit side, 0.5 splits it equally and 1 sends all of it through. Default 0.75 favors the side facing away. Affects direct and ambient lighting without changing reflected light or the total subsurface strength."));

				ImGui::TreePop();
			}
			if (ImGui::TreeNodeEx(T(TKEY("thin_surface"), "Thin Surface"))) {
				if (ImGui::Checkbox(T(TKEY("thin_surface_enabled"), "Thin Surface"), &selectedPbrTextureSet->thinSurface)) {
					wasEdited = true;
				}
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("thin_surface_enabled_tooltip"), "Lights the material as a thin two-sided sheet, such as leaves, paper or cloth. Each side is shaded from its own face, and subsurface light passes through to the side facing away from a light. Does not apply to landscape, coat or hair materials. The NIF Anisotropic Lighting flag also enables this independently of this checkbox."));
				if (ImGui::Checkbox(T(TKEY("foliage_enabled"), "Foliage"), &selectedPbrTextureSet->foliage)) {
					wasEdited = true;
				}
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("foliage_enabled_tooltip"), "Thin surface lighting with foliage approximations: shadows and sky occlusion assume nearby occluders are leaves that pass some light, and normal-map roughness is filtered for leaf cards. Implies Thin Surface. Grass and trees with subsurface use it automatically. The NIF Effect Lighting flag also enables this independently of this checkbox, except on coat or hair materials."));
				wasEdited |= ImGui::SliderFloat(T(TKEY("thin_surface_specular_weight"), "Front Specular Weight"), &selectedPbrTextureSet->thinSurfaceSpecularWeight, 0.f, 1.f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
				wasEdited |= ImGui::SliderFloat(T(TKEY("thin_surface_back_specular_weight"), "Back Specular Weight"), &selectedPbrTextureSet->thinSurfaceBackSpecularWeight, 0.f, 1.f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
				wasEdited |= ImGui::SliderFloat(T(TKEY("thin_surface_back_roughness_scale"), "Back Roughness Scale"), &selectedPbrTextureSet->thinSurfaceBackRoughnessScale, 0.f, 3.f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("thin_surface_tooltip"), "For thin surfaces, specular weights scale the complete surface reflection of each side, including grazing angles, for direct and indirect lighting. Roughness scale applies to back faces. Defaults: 0.5, 0.5, 1.0. Front and back follow mesh winding."));
				ImGui::TreePop();
			}
			if (ImGui::TreeNodeEx(T(TKEY("coat"), "Coat"))) {
				if (ImGui::ColorPicker3(T(TKEY("coat_color"), "Coat Color"), &selectedPbrTextureSet->coatColor.red)) {
					wasEdited = true;
				}
				if (ImGui::SliderFloat(T(TKEY("coat_strength"), "Coat Strength"), &selectedPbrTextureSet->coatStrength, 0.f, 1.f, "%.3f")) {
					wasEdited = true;
				}
				if (ImGui::SliderFloat(T(TKEY("coat_roughness"), "Coat Roughness"), &selectedPbrTextureSet->coatRoughness, 0.f, 1.f, "%.3f")) {
					wasEdited = true;
				}
				if (ImGui::SliderFloat(T(TKEY("coat_specular_level"), "Coat Specular Level"), &selectedPbrTextureSet->coatSpecularLevel, 0.f, 1.f, "%.3f")) {
					wasEdited = true;
				}
				if (ImGui::SliderFloat(T(TKEY("inner_layer_displacement_offset"), "Inner Layer Displacement Offset"), &selectedPbrTextureSet->innerLayerDisplacementOffset, 0.f, 3.f, "%.3f")) {
					wasEdited = true;
				}
				ImGui::TreePop();
			}
			if (ImGui::TreeNodeEx(T(TKEY("glint"), "Glint"))) {
				if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &selectedPbrTextureSet->glintParameters.enabled)) {
					wasEdited = true;
				}
				if (selectedPbrTextureSet->glintParameters.enabled) {
					if (ImGui::SliderFloat(T(TKEY("screenspace_scale"), "Screenspace Scale"), &selectedPbrTextureSet->glintParameters.screenSpaceScale, 0.f, 3.f, "%.3f")) {
						wasEdited = true;
					}
					if (ImGui::SliderFloat(T(TKEY("log_microfacet_density"), "Log Microfacet Density"), &selectedPbrTextureSet->glintParameters.logMicrofacetDensity, 0.f, 40.f, "%.3f")) {
						wasEdited = true;
					}
					if (ImGui::SliderFloat(T(TKEY("microfacet_roughness"), "Microfacet Roughness"), &selectedPbrTextureSet->glintParameters.microfacetRoughness, 0.f, 1.f, "%.3f")) {
						wasEdited = true;
					}
					if (ImGui::SliderFloat(T(TKEY("density_randomization"), "Density Randomization"), &selectedPbrTextureSet->glintParameters.densityRandomization, 0.f, 5.f, "%.3f")) {
						wasEdited = true;
					}
				}
				ImGui::TreePop();
			}
			if (wasEdited) {
				// A copy: the sliders can change the set again before the write runs.
				GameThread::Queue("TruePBR: the menu's edit of the live materials", [selected = selectedPbrTextureSet, data = *selectedPbrTextureSet] {
					std::lock_guard lock(BSLightingShaderMaterialPBR::AllMutex);
					for (auto& [material, extensions] : BSLightingShaderMaterialPBR::All) {
						if (extensions.textureSetData == selected) {
							material->ApplyTextureSetData(data);
						}
					}
					std::lock_guard landscapeLock(BSLightingShaderMaterialPBRLandscape::AllMutex);
					for (auto& [material, textureSets] : BSLightingShaderMaterialPBRLandscape::All) {
						for (uint32_t textureSetIndex = 0; textureSetIndex < BSLightingShaderMaterialPBRLandscape::NumTiles; ++textureSetIndex) {
							if (textureSets[textureSetIndex] == selected) {
								const DrawcallLimitFix::MaterialWriteScope written{ material };
								SetupPBRLandscapeTextureParameters(*material, data, textureSetIndex);
							}
						}
					}
				});
			}
			if (selectedPbrTextureSet != nullptr) {
				if (Util::Button(T(TKEY("save"), "Save"))) {
					PNState::SavePBRRecordConfig("Data\\PBRTextureSets", selectedPbrTextureSetName, *selectedPbrTextureSet);
				}
			}
		}
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx(T(TKEY("material_object_settings"), "Material Object Settings"), ImGuiTreeNodeFlags_DefaultOpen)) {
		if (Util::SearchableCombo(T(TKEY("material_object"), "Material Object"), selectedPbrMaterialObjectName, pbrMaterialObjects)) {
			selectedPbrMaterialObject = &pbrMaterialObjects[selectedPbrMaterialObjectName];
		}

		if (selectedPbrMaterialObject != nullptr) {
			bool wasEdited = false;
			if (ImGui::TreeNodeEx(T(TKEY("base_color_scale"), "Base Color Scale"), ImGuiTreeNodeFlags_DefaultOpen)) {
				auto resetBaseColorScaleLabel = std::string(T(TKEY("reset_to_1_0"), "Reset to 1.0")) + "##BaseColorScale";
				if (Util::Button(resetBaseColorScaleLabel.c_str())) {
					selectedPbrMaterialObject->baseColorScale = { 1.f, 1.f, 1.f };
					wasEdited = true;
				}

				const float indent = ImGui::GetCursorPosX();
				const float defaultItemWidth = ImGui::CalcItemWidth();
				const float letterColWidth = ImGui::CalcTextSize("Green").x + ImGui::GetStyle().ItemSpacing.x;
				const float sliderStartX = indent + letterColWidth;
				const float sliderWidth = defaultItemWidth - (sliderStartX - ImGui::GetStyle().ItemSpacing.x);
				const float colorLabelStartX = sliderStartX - ImGui::GetStyle().ItemSpacing.x - letterColWidth;

				ImGui::AlignTextToFramePadding();
				ImGui::SetCursorPosX(colorLabelStartX);
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.9f, 0.3f, 0.3f, 1.0f));
				ImGui::TextUnformatted(T(TKEY("red"), "Red"));
				ImGui::PopStyleColor();
				ImGui::SameLine(sliderStartX);
				ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.4f, 0.1f, 0.1f, 0.6f));
				ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.9f, 0.3f, 0.3f, 1.0f));
				ImGui::SetNextItemWidth(sliderWidth);
				if (ImGui::SliderFloat("##BaseColorScaleR", &selectedPbrMaterialObject->baseColorScale[0], 0.f, 10.f, "%.3f")) {
					wasEdited = true;
				}
				ImGui::PopStyleColor(2);

				ImGui::AlignTextToFramePadding();
				ImGui::SetCursorPosX(colorLabelStartX);
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 0.9f, 0.3f, 1.0f));
				ImGui::TextUnformatted(T(TKEY("green"), "Green"));
				ImGui::PopStyleColor();
				ImGui::SameLine(sliderStartX);
				ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.1f, 0.4f, 0.1f, 0.6f));
				ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.3f, 0.9f, 0.3f, 1.0f));
				ImGui::SetNextItemWidth(sliderWidth);
				if (ImGui::SliderFloat("##BaseColorScaleG", &selectedPbrMaterialObject->baseColorScale[1], 0.f, 10.f, "%.3f")) {
					wasEdited = true;
				}
				ImGui::PopStyleColor(2);

				ImGui::AlignTextToFramePadding();
				ImGui::SetCursorPosX(colorLabelStartX);
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 0.3f, 0.9f, 1.0f));
				ImGui::TextUnformatted(T(TKEY("blue"), "Blue"));
				ImGui::PopStyleColor();
				ImGui::SameLine(sliderStartX);
				ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.1f, 0.1f, 0.4f, 0.6f));
				ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.3f, 0.3f, 0.9f, 1.0f));
				ImGui::SetNextItemWidth(sliderWidth);
				if (ImGui::SliderFloat("##BaseColorScaleB", &selectedPbrMaterialObject->baseColorScale[2], 0.f, 10.f, "%.3f")) {
					wasEdited = true;
				}
				ImGui::PopStyleColor(2);

				ImGui::TreePop();
			}
			if (ImGui::SliderFloat(T(TKEY("roughness"), "Roughness"), &selectedPbrMaterialObject->roughness, 0.f, 1.f, "%.3f")) {
				wasEdited = true;
			}
			if (ImGui::SliderFloat(T(TKEY("material_specular_level"), "Specular Level"), &selectedPbrMaterialObject->specularLevel, 0.f, 1.f, "%.3f")) {
				wasEdited = true;
			}
			if (ImGui::TreeNodeEx(T(TKEY("material_glint"), "Glint"))) {
				if (ImGui::Checkbox(T(TKEY("material_glint_enabled"), "Enabled"), &selectedPbrMaterialObject->glintParameters.enabled)) {
					wasEdited = true;
				}
				if (selectedPbrMaterialObject->glintParameters.enabled) {
					if (ImGui::SliderFloat(T(TKEY("material_screenspace_scale"), "Screenspace Scale"), &selectedPbrMaterialObject->glintParameters.screenSpaceScale, 0.f, 3.f, "%.3f")) {
						wasEdited = true;
					}
					if (ImGui::SliderFloat(T(TKEY("material_log_microfacet_density"), "Log Microfacet Density"), &selectedPbrMaterialObject->glintParameters.logMicrofacetDensity, 0.f, 40.f, "%.3f")) {
						wasEdited = true;
					}
					if (ImGui::SliderFloat(T(TKEY("material_microfacet_roughness"), "Microfacet Roughness"), &selectedPbrMaterialObject->glintParameters.microfacetRoughness, 0.f, 1.f, "%.3f")) {
						wasEdited = true;
					}
					if (ImGui::SliderFloat(T(TKEY("material_density_randomization"), "Density Randomization"), &selectedPbrMaterialObject->glintParameters.densityRandomization, 0.f, 5.f, "%.3f")) {
						wasEdited = true;
					}
				}
				ImGui::TreePop();
			}
			if (wasEdited) {
				PublishMaterialObjects();
				GameThread::Queue("TruePBR: the menu's edit of the live materials", [selected = selectedPbrMaterialObject, data = *selectedPbrMaterialObject] {
					std::lock_guard lock(BSLightingShaderMaterialPBR::AllMutex);
					for (auto& [material, extensions] : BSLightingShaderMaterialPBR::All) {
						if (extensions.materialObjectData == selected) {
							material->ApplyMaterialObjectData(data);
						}
					}
				});
			}
			if (selectedPbrMaterialObject != nullptr) {
				if (Util::Button(T(TKEY("material_save"), "Save"))) {
					PNState::SavePBRRecordConfig("Data\\PBRMaterialObjects", selectedPbrMaterialObjectName, *selectedPbrMaterialObject);
				}
			}
		}
		ImGui::TreePop();
	}
}

void TruePBR::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	ImGui::Checkbox(T(TKEY("enable_verbose_json_logging"), "Enable verbose json logging"), &enableVerboseJsonLogging);
}

void TruePBR::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["EnableVerboseJsonLogging"] = enableVerboseJsonLogging;
}

void TruePBR::LoadSettings(json& o_json)
{
	settings = o_json;
	enableVerboseJsonLogging = o_json.value("EnableVerboseJsonLogging", false);
}

void TruePBR::RestoreDefaultSettings()
{
	settings = {};
	enableVerboseJsonLogging = false;
}

#undef I18N_KEY_PREFIX

namespace
{
	TruePBR::HybridMaterial RowOf(const TruePBR::PBRMaterialObjectData& a_data)
	{
		const auto& g = a_data.glintParameters;
		return { a_data.baseColorScale, a_data.roughness, a_data.specularLevel, g.enabled, {},
			{ g.screenSpaceScale, 40.f - g.logMicrofacetDensity, g.microfacetRoughness, g.densityRandomization } };
	}
}

void TruePBR::SetupResources()
{
	SetupTextureSetData();
	// Live materials and geometries retain their config pointers and indices across renderer setup.
	if (pbrMaterialObjects.empty())
		SetupMaterialObjectData();
	PublishMaterialObjects();
}

void TruePBR::PublishMaterialObjects()
{
	if (pbrMaterialObjects.empty())
		return;
	auto rows = std::make_shared<HybridMaterials>(pbrMaterialObjects.size());
	for (const auto& [editorId, data] : pbrMaterialObjects)
		(*rows)[data.bindingIndex] = RowOf(data);
	hybridMaterials.store(std::move(rows));
}

void TruePBR::PostSetupResources()
{
	glintsNoise = RenderGraph::PublishFileTexture("Data\\Shaders\\Common\\Glints\\noise.dds", kGlintsNoiseId);
}

void TruePBR::SetupTextureSetData()
{
	if (enableVerboseJsonLogging) {
		logger::info("[TruePBR] loading PBR texture set configs");
	}

	pbrTextureSets.clear();

	PNState::ReadPBRRecordConfigs("Data\\PBRTextureSets", [this](const std::string& editorId, const json& config) {
		try {
			pbrTextureSets.insert_or_assign(editorId, config);
			return true;
		} catch (const std::exception& e) {
			logger::error("Failed to deserialize config for {}: {}.", editorId, e.what());
			return false;
		} }, enableVerboseJsonLogging);
}

TruePBR::PBRTextureSetData* TruePBR::GetPBRTextureSetData(const RE::TESForm* textureSet)
{
	if (textureSet == nullptr) {
		return nullptr;
	}

	auto it = pbrTextureSets.find(textureSet->GetFormEditorID());
	if (it == pbrTextureSets.end()) {
		return nullptr;
	}
	return &it->second;
}

bool TruePBR::IsPBRTextureSet(const RE::TESForm* textureSet)
{
	return GetPBRTextureSetData(textureSet) != nullptr;
}

const RE::BSFixedString& TruePBR::GetMaterialObjectKey() const
{
	static const RE::BSFixedString key(kMaterialObjectKey);
	return key;
}

void TruePBR::SetupMaterialObjectData()
{
	if (enableVerboseJsonLogging) {
		logger::info("[TruePBR] loading PBR material object configs");
	}

	pbrMaterialObjects.clear();

	PNState::ReadPBRRecordConfigs("Data\\PBRMaterialObjects", [this](const std::string& editorId, const json& config) {
		try {
			pbrMaterialObjects.insert_or_assign(editorId, config);
			return true;
		} catch (const std::exception& e) {
			logger::error("Failed to deserialize config for {}: {}.", editorId, e.what());
			return false;
		} }, enableVerboseJsonLogging);

	int32_t index = 0;
	for (auto& [_, data] : pbrMaterialObjects)
		data.bindingIndex = index++;
}

TruePBR::PBRMaterialObjectData* TruePBR::GetPBRMaterialObjectData(const RE::TESForm* materialObject)
{
	if (materialObject == nullptr) {
		return nullptr;
	}

	auto it = pbrMaterialObjects.find(materialObject->GetFormEditorID());
	if (it == pbrMaterialObjects.end()) {
		return nullptr;
	}
	return &it->second;
}

bool TruePBR::IsPBRMaterialObject(const RE::TESForm* materialObject)
{
	return GetPBRMaterialObjectData(materialObject) != nullptr;
}

namespace Permutations
{
	template <typename RangeType>
	std::unordered_set<uint32_t> GenerateFlagPermutations(const RangeType& flags, uint32_t constantFlags)
	{
		std::vector<uint32_t> flagValues;
		std::ranges::transform(flags, std::back_inserter(flagValues), [](auto flag) { return static_cast<uint32_t>(flag); });
		const uint32_t size = static_cast<uint32_t>(flagValues.size());

		std::unordered_set<uint32_t> result;
		for (uint32_t mask = 0; mask < (1u << size); ++mask) {
			uint32_t flag = constantFlags;
			for (size_t index = 0; index < size; ++index) {
				if (mask & (1 << index)) {
					flag |= flagValues[index];
				}
			}
			result.insert(flag);
		}

		return result;
	}

	uint32_t GetLightingShaderDescriptor(SIE::ShaderCache::LightingShaderTechniques technique, uint32_t flags)
	{
		return ((static_cast<uint32_t>(technique) & 0x3F) << 24) | flags;
	}

	void AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques technique, const std::unordered_set<uint32_t>& flags, std::unordered_set<uint32_t>& result)
	{
		for (uint32_t flag : flags) {
			result.insert(GetLightingShaderDescriptor(technique, flag));
		}
	}

	std::unordered_set<uint32_t> GeneratePBRLightingPixelPermutations()
	{
		using enum SIE::ShaderCache::LightingShaderFlags;

		constexpr std::array defaultFlags{ Deferred, AnisoLighting, Skinned, DoAlphaTest };
		constexpr std::array projectedUvFlags{ Deferred, AnisoLighting, DoAlphaTest, Snow };
		constexpr std::array lodObjectsFlags{ Deferred, WorldMap, DoAlphaTest, ProjectedUV };
		constexpr std::array treeFlags{ Deferred, AnisoLighting, Skinned, DoAlphaTest };
		constexpr std::array landFlags{ Deferred, AnisoLighting };

		constexpr uint32_t defaultConstantFlags = static_cast<uint32_t>(TruePbr) | static_cast<uint32_t>(VC);
		constexpr uint32_t projectedUvConstantFlags = static_cast<uint32_t>(TruePbr) | static_cast<uint32_t>(VC) | static_cast<uint32_t>(ProjectedUV);

		const std::unordered_set<uint32_t> defaultFlagValues = GenerateFlagPermutations(defaultFlags, defaultConstantFlags);
		const std::unordered_set<uint32_t> projectedUvFlagValues = GenerateFlagPermutations(projectedUvFlags, projectedUvConstantFlags);
		const std::unordered_set<uint32_t> lodObjectsFlagValues = GenerateFlagPermutations(lodObjectsFlags, defaultConstantFlags);
		const std::unordered_set<uint32_t> treeFlagValues = GenerateFlagPermutations(treeFlags, defaultConstantFlags);
		const std::unordered_set<uint32_t> landFlagValues = GenerateFlagPermutations(landFlags, defaultConstantFlags);

		std::unordered_set<uint32_t> result;
		AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques::None, defaultFlagValues, result);
		AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques::None, projectedUvFlagValues, result);
		if (!globals::features::truePBR.pbrMaterialObjects.empty()) {
			const auto hybridFlags = GenerateFlagPermutations(std::array{ Deferred, DoAlphaTest, AnisoLighting },
				static_cast<uint32_t>(PbrMato) | static_cast<uint32_t>(VC) | static_cast<uint32_t>(ProjectedUV));
			AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques::None, hybridFlags, result);
			AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques::Envmap, hybridFlags, result);
		}
		AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques::LODObjects, lodObjectsFlagValues, result);
		AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques::LODObjectHD, lodObjectsFlagValues, result);
		AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques::TreeAnim, treeFlagValues, result);
		AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques::MTLand, landFlagValues, result);
		AddLightingShaderDescriptors(SIE::ShaderCache::LightingShaderTechniques::MTLandLODBlend, landFlagValues, result);
		return result;
	}

	std::unordered_set<uint32_t> GeneratePBRUtilityPixelPermutations()
	{
		using enum SIE::ShaderCache::UtilityShaderFlags;

		constexpr std::array flags{ Vc, AlphaTest, TreeAnim };
		constexpr uint32_t constantFlags = static_cast<uint32_t>(Texture) | static_cast<uint32_t>(RenderBaseTexture) | static_cast<uint32_t>(TruePbr);

		return GenerateFlagPermutations(flags, constantFlags);
	}
}

void TruePBR::GenerateShaderPermutations(RE::BSShader* shader)
{
	auto state = globals::state;
	if (shader->shaderType == RE::BSShader::Type::Lighting) {
		const auto pixelPermutations = Permutations::GeneratePBRLightingPixelPermutations();
		for (auto descriptor : pixelPermutations) {
			auto vertexShaderDesriptor = descriptor;
			auto pixelShaderDescriptor = descriptor;
			state->ModifyShaderLookup(*shader, vertexShaderDesriptor, pixelShaderDescriptor);
			DrawcallLimitFix::QueueStartupStages(*shader, true, pixelShaderDescriptor);
		}
	} else if (shader->shaderType == RE::BSShader::Type::Utility) {
		for (auto descriptor : Permutations::GeneratePBRUtilityPixelPermutations()) {
			DrawcallLimitFix::QueueStartupStages(*shader, true, descriptor);
		}
	}
}

struct BSLightingShaderProperty_LoadBinary
{
	static void thunk(RE::BSLightingShaderProperty* property, RE::NiStream& stream)
	{
		using enum RE::BSShaderProperty::EShaderPropertyFlag;

		RE::BSShaderMaterial::Feature feature = RE::BSShaderMaterial::Feature::kDefault;
		stream.iStr->read(&feature, 1);

		{
			auto vtable = REL::Relocation<void***>(RE::NiShadeProperty::VTABLE[0]);
			auto baseMethod = reinterpret_cast<void (*)(RE::NiShadeProperty*, RE::NiStream&)>((vtable.get()[0x18]));
			baseMethod(property, stream);
		}

		stream.iStr->read(&property->flags, 1);

		bool isPbr = false;
		{
			RE::BSLightingShaderMaterialBase* material = nullptr;
			if (property->flags.any(kMenuScreen)) {
				auto* pbrMaterial = BSLightingShaderMaterialPBR::Make();
				pbrMaterial->inputFilePath = stream.inputFilePath;
				pbrMaterial->loadedWithFeature = feature;
				material = pbrMaterial;
				isPbr = true;
			} else {
				material = RE::BSLightingShaderMaterialBase::CreateMaterial(feature);
			}
			property->SetMaterial(nullptr, false);
			property->material = material;
		}

		{
			stream.iStr->read(&property->material->texCoordOffset[0].x, 1);
			stream.iStr->read(&property->material->texCoordOffset[0].y, 1);
			stream.iStr->read(&property->material->texCoordScale[0].x, 1);
			stream.iStr->read(&property->material->texCoordScale[0].y, 1);

			property->material->texCoordOffset[1] = property->material->texCoordOffset[0];
			property->material->texCoordScale[1] = property->material->texCoordScale[0];
		}

		stream.LoadLinkID();

		{
			RE::NiColor emissiveColor{};
			stream.iStr->read(&emissiveColor.red, 1);
			stream.iStr->read(&emissiveColor.green, 1);
			stream.iStr->read(&emissiveColor.blue, 1);

			if (property->emissiveColor != nullptr && property->flags.any(kOwnEmit)) {
				*property->emissiveColor = emissiveColor;
			}
		}

		stream.iStr->read(&property->emissiveMult, 1);

		static_cast<RE::BSLightingShaderMaterialBase*>(property->material)->LoadBinary(stream);

		if (isPbr) {
			auto pbrMaterial = static_cast<BSLightingShaderMaterialPBR*>(property->material);
			if (property->flags.any(kMultiLayerParallax)) {
				pbrMaterial->pbrFlags.set(PBRFlags::TwoLayer);
				if (property->flags.any(kSoftLighting)) {
					pbrMaterial->pbrFlags.set(PBRFlags::InterlayerParallax);
				}
				if (property->flags.any(kBackLighting)) {
					pbrMaterial->pbrFlags.set(PBRFlags::CoatNormal);
				}
				if (property->flags.any(kEffectLighting)) {
					pbrMaterial->pbrFlags.set(PBRFlags::ColoredCoat);
				}
			} else if (property->flags.any(kBackLighting)) {
				pbrMaterial->pbrFlags.set(PBRFlags::HairMarschner);
			} else {
				// These NIF flags select thin-surface behavior only outside coat and hair materials.
				if (property->flags.any(kAnisotropicLighting)) {
					pbrMaterial->nifThinSurfaceFlags.set(PBRFlags::ThinSurface);
				}
				if (property->flags.any(kEffectLighting)) {
					pbrMaterial->nifThinSurfaceFlags.set(PBRFlags::Foliage);
				}
				pbrMaterial->pbrFlags.set(pbrMaterial->nifThinSurfaceFlags.get());

				if (property->flags.any(kRimLighting)) {
					pbrMaterial->pbrFlags.set(PBRFlags::Subsurface);
				}
				if (property->flags.any(kSoftLighting)) {
					pbrMaterial->pbrFlags.set(PBRFlags::Fuzz);
				} else if (property->flags.any(kFitSlope)) {
					pbrMaterial->glintParameters.enabled = true;
				}
			}

			// It was a bad idea originally to use kMenuScreen flag to enable PBR since it's actually used for world map
			// meshes. But it was too late to move to use different flag so internally we use kVertexLighting instead
			// as it's not used for Lighting shader.
			property->flags.set(kVertexLighting);

			property->flags.reset(kMenuScreen, kSpecular, kGlowMap, kEnvMap, kMultiLayerParallax, kSoftLighting, kRimLighting, kBackLighting, kAnisotropicLighting, kEffectLighting, kFitSlope);
		} else {
			// There are some modded non-PBR meshes with kVertexLighting enabled.
			property->flags.reset(kVertexLighting);
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

bool TruePBR::IsPBRShaderProperty(const RE::BSShaderProperty* property)
{
	// A plugin can swap a PBR property's material for a vanilla one with the same feature and leave the flag set.
	const auto* material = property->material;
	return property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting) &&
	       (IsMaterialOfType<BSLightingShaderMaterialPBR>(material) || IsMaterialOfType<BSLightingShaderMaterialPBRLandscape>(material));
}

/** @brief Returns the values of a NiFloatsExtraData block, or an empty span when it is absent or malformed. */
static std::span<const float> GetNifFloats(RE::BSLightingShaderProperty* property, const char* name, std::uint32_t count, const RE::NiStream& stream)
{
	const auto* extra = property->GetExtraData(name);
	if (!extra) {
		return {};
	}

	const auto* floats = netimmerse_cast<const RE::NiFloatsExtraData*>(extra);
	if (!floats || floats->size != count || !floats->value) {
		logger::warn("[TruePBR] {} has invalid {} extra data, expected {} floats", stream.inputFilePath, name, count);
		return {};
	}

	return { floats->value, floats->size };
}

struct BSLightingShaderProperty_PostLinkObject
{
	static void thunk(RE::BSLightingShaderProperty* property, RE::NiStream& stream)
	{
		func(property, stream);
		if (!TruePBR::IsPBRShaderProperty(property)) {
			return;
		}

		const auto thinSurfaceParameters = GetNifFloats(property, "PBRThinSurface", 4, stream);
		const auto fuzzParameters = GetNifFloats(property, "PBRFuzz", 2, stream);
		if (thinSurfaceParameters.empty() && fuzzParameters.empty()) {
			return;
		}

		auto* material = static_cast<BSLightingShaderMaterialPBR*>(property->material);
		if (material->pbrFlags.any(PBRFlags::TwoLayer, PBRFlags::HairMarschner)) {
			return;
		}

		// Per-NIF values must not modify a material shared by another shader property.
		BSLightingShaderMaterialPBR source;
		source.CopyMembers(material);
		if (const auto* textureSetData = BSLightingShaderMaterialPBR::GetExtensions(&source).textureSetData) {
			source.ApplyTextureSetData(*textureSetData);
		}

		bool applied = false;
		if (!thinSurfaceParameters.empty()) {
			if (source.ApplyNifThinSurfaceParameters(thinSurfaceParameters)) {
				applied = true;
			} else {
				logger::warn("[TruePBR] {} has non-finite PBRThinSurface parameters", stream.inputFilePath);
			}
		}
		if (!fuzzParameters.empty()) {
			if (source.ApplyNifFuzzParameters(fuzzParameters)) {
				applied = true;
			} else {
				logger::warn("[TruePBR] {} has invalid PBRFuzz values, expected finite roughness and 0 or 1", stream.inputFilePath);
			}
		}

		if (applied) {
			property->SetMaterial(&source, true);
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

static bool HasDisplacementTexture(const BSLightingShaderMaterialPBR* material)
{
	return material->displacementTexture != nullptr &&
	       material->displacementTexture != CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack;
}

void SetupPBRLandscapeTextureParameters(BSLightingShaderMaterialPBRLandscape& material, const TruePBR::PBRTextureSetData& textureSetData, uint32_t textureIndex)
{
	material.displacementScales[textureIndex] = textureSetData.displacementScale;
	material.roughnessScales[textureIndex] = textureSetData.roughnessScale;
	material.specularLevels[textureIndex] = textureSetData.specularLevel;
	material.glintParameters[textureIndex] = textureSetData.glintParameters;
}

void SetupLandscapeTexture(BSLightingShaderMaterialPBRLandscape& material, RE::TESLandTexture& landTexture, uint32_t textureIndex, std::array<TruePBR::PBRTextureSetData*, BSLightingShaderMaterialPBRLandscape::NumTiles>& textureSets)
{
	if (textureIndex >= 6) {
		return;
	}

	auto textureSet = Util::GetSeasonalSwap(landTexture.textureSet);
	if (textureSet == nullptr) {
		return;
	}

	auto truePBR = &globals::features::truePBR;
	auto* textureSetData = truePBR->GetPBRTextureSetData(textureSet);
	const bool isPbr = textureSetData != nullptr;

	textureSets[textureIndex] = textureSetData;

	textureSet->SetTexture(BSLightingShaderMaterialPBRLandscape::BaseColorTexture, material.landscapeBaseColorTextures[textureIndex]);
	textureSet->SetTexture(BSLightingShaderMaterialPBRLandscape::NormalTexture, material.landscapeNormalTextures[textureIndex]);

	if (isPbr) {
		textureSet->SetTexture(BSLightingShaderMaterialPBRLandscape::RmaosTexture, material.landscapeRMAOSTextures[textureIndex]);
		textureSet->SetTexture(BSLightingShaderMaterialPBRLandscape::DisplacementTexture, material.landscapeDisplacementTextures[textureIndex]);
		SetupPBRLandscapeTextureParameters(material, *textureSetData, textureIndex);
	}
	material.isPbr[textureIndex] = isPbr;

	if (material.landscapeBaseColorTextures[textureIndex] != nullptr) {
		material.numLandscapeTextures = std::max(material.numLandscapeTextures, textureIndex + 1);
	}
}

RE::TESLandTexture* GetDefaultLandTexture()
{
	static const auto defaultLandTextureAddress = REL::Relocation<RE::TESLandTexture**>(RELOCATION_ID(514783, 400936));
	return *defaultLandTextureAddress;
}

bool TruePBR::IsPBRLand(const RE::TESObjectLAND* land)
{
	if (land == nullptr || land->loadedData == nullptr) {
		return false;
	}

	for (uint32_t quadIndex = 0; quadIndex < 4; ++quadIndex) {
		if (land->loadedData->defQuadTextures[quadIndex] != nullptr) {
			if (IsPBRTextureSet(Util::GetSeasonalSwap(land->loadedData->defQuadTextures[quadIndex]->textureSet))) {
				return true;
			}
		} else if (defaultPbrLandTextureSet != nullptr) {
			return true;
		}
		for (uint32_t textureIndex = 0; textureIndex < 6; ++textureIndex) {
			if (land->loadedData->quadTextures[quadIndex][textureIndex] != nullptr) {
				if (IsPBRTextureSet(Util::GetSeasonalSwap(land->loadedData->quadTextures[quadIndex][textureIndex]->textureSet))) {
					return true;
				}
			}
		}
	}

	return false;
}

bool TruePBR::TESObjectLAND_SetupMaterial(RE::TESObjectLAND* land)
{
	if (!IsPBRLand(land)) {
		return false;
	}

	auto memoryManager = RE::MemoryManager::GetSingleton();

	if (land->loadedData != nullptr && land->loadedData->mesh[0] != nullptr) {
		land->data.flags.set(static_cast<RE::OBJ_LAND::Flag>(8));
		for (uint32_t quadIndex = 0; quadIndex < 4; ++quadIndex) {
			auto* quadMesh = land->loadedData->mesh[quadIndex];
			if (quadMesh == nullptr || quadMesh->GetChildren().empty() || quadMesh->GetChildren()[0] == nullptr)
				continue;

			auto shaderProperty = static_cast<RE::BSLightingShaderProperty*>(memoryManager->Allocate(sizeof(RE::BSLightingShaderProperty), 0, false));
			shaderProperty->Ctor();

			{
				BSLightingShaderMaterialPBRLandscape srcMaterial;
				shaderProperty->SetMaterial(&srcMaterial, true);
			}

			auto material = static_cast<BSLightingShaderMaterialPBRLandscape*>(shaderProperty->material);
			const auto& stateData = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData();

			for (uint32_t textureIndex = 0; textureIndex < BSLightingShaderMaterialPBRLandscape::NumTiles; ++textureIndex) {
				material->landscapeBaseColorTextures[textureIndex] = stateData.defaultTextureBlack;
				material->landscapeNormalTextures[textureIndex] = stateData.defaultTextureNormalMap;
				material->landscapeDisplacementTextures[textureIndex] = stateData.defaultTextureBlack;
				material->landscapeRMAOSTextures[textureIndex] = stateData.defaultTextureWhite;
			}

			auto& textureSets = BSLightingShaderMaterialPBRLandscape::GetTextureSets(material);

			if (auto defTexture = land->loadedData->defQuadTextures[quadIndex]) {
				SetupLandscapeTexture(*material, *defTexture, 0, textureSets);
			} else {
				SetupLandscapeTexture(*material, *GetDefaultLandTexture(), 0, textureSets);
			}
			for (uint32_t textureIndex = 0; textureIndex < BSLightingShaderMaterialPBRLandscape::NumTiles - 1; ++textureIndex) {
				if (auto landTexture = land->loadedData->quadTextures[quadIndex][textureIndex]) {
					SetupLandscapeTexture(*material, *landTexture, textureIndex + 1, textureSets);
				}
			}
			// Written in place after SetMaterial's copy: DCLF's material records follow the material's writes.
			DrawcallLimitFix::NoteMaterialWritten(material);

			if (CS_ENGINE_READ(Ini, globals::game::bEnableLandFade)->GetBool()) {
				shaderProperty->unk108 = false;
			}

			bool noLODLandBlend = false;
			auto tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
			auto worldSpace = tes->GetRuntimeData2().worldSpace;
			if (worldSpace != nullptr) {
				if (auto terrainManager = worldSpace->GetTerrainManager()) {
					noLODLandBlend = reinterpret_cast<bool*>(terrainManager)[0x36];
				}
			}
			shaderProperty->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kMultiTextureLandscape, true);
			shaderProperty->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kReceiveShadows, true);

			shaderProperty->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kCastShadows, true);
			shaderProperty->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kNoLODLandBlend, noLODLandBlend);

			shaderProperty->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kVertexLighting, true);

			auto geometry = static_cast<RE::BSGeometry*>(quadMesh->GetChildren()[0].get());
			shaderProperty->SetupGeometry(geometry);
			// The quad is in the scene already (the land's attach ran before this hook's call returned): a scene write.
			DrawcallLimitFix::WriteShaderProperty(geometry, shaderProperty);

			CS_ENGINE_READ(ShaderManagerState, globals::game::smState)->shadowSceneNode[0]->AttachObject(geometry);
		}

		return true;
	}

	return false;
}

void TruePBR::SetupGrassMaterial(RE::BSLightingShaderProperty* sourceProperty, RE::BSLightingShaderProperty* grassProperty)
{
	if (!loaded || sourceProperty == nullptr || grassProperty == nullptr ||
		!sourceProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting) ||
		!IsMaterialOfType<BSLightingShaderMaterialPBR>(sourceProperty->material)) {
		return;
	}

	auto* sourceMaterial = static_cast<BSLightingShaderMaterialPBR*>(sourceProperty->material);

	// Populate the material before it is interned.
	BSLightingShaderMaterialPBR grassMaterial;
	grassMaterial.CopyMembers(sourceMaterial);

	// Preserve the diffuse texture selected by the grass form.
	if (grassProperty->material != nullptr) {
		auto* generatedMaterial = static_cast<RE::BSLightingShaderMaterialBase*>(grassProperty->material);
		grassMaterial.diffuseTexture = generatedMaterial->diffuseTexture;
		grassMaterial.textureClampMode = generatedMaterial->textureClampMode;
	}
	const auto& stateData = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData();
	if (grassMaterial.diffuseTexture == nullptr) {
		grassMaterial.diffuseTexture = stateData.defaultTextureWhite;
	}
	if (grassMaterial.normalTexture == nullptr) {
		grassMaterial.normalTexture = stateData.defaultTextureNormalMap;
	}
	if (grassMaterial.rmaosTexture == nullptr) {
		grassMaterial.rmaosTexture = stateData.defaultTextureWhite;
	}

	grassProperty->SetMaterial(&grassMaterial, true);
	grassProperty->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kMenuScreen, true);
}

static bool HasGrassFeaturesTexture0(const BSLightingShaderMaterialPBR* material)
{
	return material->featuresTexture0 != nullptr &&
	       material->featuresTexture0 != CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData().defaultTextureWhite;
}

static bool HasGrassFeaturesTexture1(const BSLightingShaderMaterialPBR* material)
{
	return material->featuresTexture1 != nullptr &&
	       material->featuresTexture1 != CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData().defaultTextureWhite;
}

static bool HasGrassEmissive(const BSLightingShaderMaterialPBR* material)
{
	return material->emissiveTexture != nullptr &&
	       material->emissiveTexture != CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack;
}

TruePBR::GrassPBRConstants TruePBR::GetGrassPBRConstants(const BSLightingShaderMaterialPBR* material)
{
	stl::enumeration<PBRShaderFlags> shaderFlags;
	const bool hasSubsurface = material->pbrFlags.any(PBRFlags::Subsurface) &&
	                           !material->pbrFlags.any(PBRFlags::TwoLayer) &&
	                           !material->pbrFlags.any(PBRFlags::HairMarschner);
	if (hasSubsurface) {
		shaderFlags.set(PBRShaderFlags::Subsurface);
		if (HasGrassFeaturesTexture0(material)) {
			shaderFlags.set(PBRShaderFlags::HasFeaturesTexture0);
		}
	}
	const bool hasFuzz = material->pbrFlags.any(PBRFlags::Fuzz) &&
	                     !material->pbrFlags.any(PBRFlags::TwoLayer) &&
	                     !material->pbrFlags.any(PBRFlags::HairMarschner);
	if (hasFuzz) {
		shaderFlags.set(PBRShaderFlags::Fuzz);
		if (HasGrassFeaturesTexture1(material)) {
			shaderFlags.set(PBRShaderFlags::HasFeaturesTexture1);
		}
	}
	if (HasGrassEmissive(material)) {
		shaderFlags.set(PBRShaderFlags::HasEmissive);
	}
	if (HasDisplacementTexture(material)) {
		shaderFlags.set(PBRShaderFlags::HasDisplacement);
	}

	const auto& subsurfaceColor = material->GetSubsurfaceColor();
	const auto& fuzzColor = material->GetFuzzColor();
	const auto& thinSurfaceParams = material->GetThinSurfaceParameters();
	return {
		shaderFlags.underlying(),
		{ material->GetRoughnessScale(), material->GetSpecularLevel(), 1.0f },
		{ hasSubsurface ? subsurfaceColor.red : 0.0f, hasSubsurface ? subsurfaceColor.green : 0.0f,
			hasSubsurface ? subsurfaceColor.blue : 0.0f, hasSubsurface ? material->GetSubsurfaceOpacity() : 1.0f },
		{ hasFuzz ? fuzzColor.red : 0.0f, hasFuzz ? fuzzColor.green : 0.0f,
			hasFuzz ? fuzzColor.blue : 0.0f, hasFuzz ? material->GetFuzzWeight() : 0.0f },
		{ material->GetSubsurfaceBalance(), thinSurfaceParams[0], thinSurfaceParams[1], thinSurfaceParams[2] },
		{ material->GetFuzzRoughness(), material->GetDisplacementScale(), 0.f, 0.f }
	};
}

struct TESForm_GetFormEditorID
{
	static const char* thunk(const RE::TESForm* form)
	{
		return Util::EditorIDCache::Find(form->GetFormID());
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSTempEffectSimpleDecal_SetupGeometry
{
	static void thunk(RE::BSTempEffectSimpleDecal* decal, RE::BSGeometry* geometry, RE::BGSTextureSet* textureSet, bool blended)
	{
		func(decal, geometry, textureSet, blended);
		auto* singleton = &globals::features::truePBR;
		auto unknownProperty = geometry->GetGeometryRuntimeData().shaderProperty.get();
		if (auto shaderProperty = unknownProperty->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get() ? static_cast<RE::BSLightingShaderProperty*>(unknownProperty) : nullptr;
			shaderProperty != nullptr && singleton->IsPBRTextureSet(textureSet)) {
			{
				BSLightingShaderMaterialPBR srcMaterial;
				shaderProperty->SetMaterial(&srcMaterial, true);
			}

			auto pbrMaterial = static_cast<BSLightingShaderMaterialPBR*>(shaderProperty->material);
			pbrMaterial->OnLoadTextureSet(0, textureSet);

			constexpr static RE::NiColor whiteColor(1.f, 1.f, 1.f);
			*shaderProperty->emissiveColor = whiteColor;
			const bool hasEmissive = pbrMaterial->emissiveTexture != nullptr && pbrMaterial->emissiveTexture != CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack;
			shaderProperty->emissiveMult = hasEmissive ? 1.f : 0.f;

			{
				using enum RE::BSShaderProperty::EShaderPropertyFlag8;
				shaderProperty->SetFlags(kParallaxOcclusion, false);
				shaderProperty->SetFlags(kParallax, false);
				shaderProperty->SetFlags(kGlowMap, false);
				shaderProperty->SetFlags(kEnvMap, false);
				shaderProperty->SetFlags(kSpecular, false);

				shaderProperty->SetFlags(kVertexLighting, true);
			}
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSTempEffectGeometryDecal_Initialize
{
	static void thunk(RE::BSTempEffectGeometryDecal* decal)
	{
		func(decal);
		auto* singleton = &globals::features::truePBR;

		if (decal->decal != nullptr && singleton->IsPBRTextureSet(decal->texSet)) {
			auto shaderProperty = static_cast<RE::BSLightingShaderProperty*>(RE::MemoryManager::GetSingleton()->Allocate(sizeof(RE::BSLightingShaderProperty), 0, false));
			shaderProperty->Ctor();

			{
				BSLightingShaderMaterialPBR srcMaterial;
				shaderProperty->SetMaterial(&srcMaterial, true);
			}

			auto pbrMaterial = static_cast<BSLightingShaderMaterialPBR*>(shaderProperty->material);
			pbrMaterial->OnLoadTextureSet(0, decal->texSet);

			constexpr static RE::NiColor whiteColor(1.f, 1.f, 1.f);
			*shaderProperty->emissiveColor = whiteColor;
			const bool hasEmissive = pbrMaterial->emissiveTexture != nullptr && pbrMaterial->emissiveTexture != CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack;
			shaderProperty->emissiveMult = hasEmissive ? 1.f : 0.f;

			{
				using enum RE::BSShaderProperty::EShaderPropertyFlag8;

				shaderProperty->SetFlags(kSkinned, true);
				shaderProperty->SetFlags(kDynamicDecal, true);
				shaderProperty->SetFlags(kZBufferTest, true);
				shaderProperty->SetFlags(kZBufferWrite, false);

				shaderProperty->SetFlags(kVertexLighting, true);
			}

			if (auto* alphaProperty = static_cast<RE::NiAlphaProperty*>(decal->decal->GetGeometryRuntimeData().alphaProperty.get())) {
				DrawcallLimitFix::WriteAlphaFlags(alphaProperty, static_cast<std::uint16_t>((alphaProperty->alphaFlags & ~0x1FE) | 0xED));
			}

			shaderProperty->SetupGeometry(decal->decal.get());
			DrawcallLimitFix::WriteShaderProperty(decal->decal.get(), shaderProperty);
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct TESBoundObject_Clone3D
{
	static RE::NiAVObject* thunk(RE::TESBoundObject* object, RE::TESObjectREFR* ref, bool arg3)
	{
		auto truePBR = &globals::features::truePBR;
		auto* result = func(object, ref, arg3);
		if (result != nullptr && ref != nullptr && ref->data.objectReference != nullptr && ref->data.objectReference->formType == RE::FormType::Static) {
			auto* stat = static_cast<RE::TESObjectSTAT*>(ref->data.objectReference);
			RE::BGSMaterialObject* currentMato = stat->data.materialObj;

			auto* pbrData = (currentMato != nullptr && currentMato->directionalData.singlePass) ? truePBR->GetPBRMaterialObjectData(currentMato) : nullptr;

			if (pbrData != nullptr) {
				RE::NiPointer<RE::NiIntegerExtraData> tag;
				RE::BSVisit::TraverseScenegraphGeometries(result, [truePBR, pbrData, ref, &tag](RE::BSGeometry* geometry) {
					if (auto* shaderProperty = static_cast<RE::BSShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get())) {
						if (shaderProperty->GetMaterialType() == RE::BSShaderMaterial::Type::kLighting &&
							shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting) &&
							IsMaterialOfType<BSLightingShaderMaterialPBR>(shaderProperty->material)) {
							if (auto* material = static_cast<BSLightingShaderMaterialPBR*>(shaderProperty->material)) {
								auto& ext = BSLightingShaderMaterialPBR::GetExtensions(material);
								const auto prevOwnerRefID = ext.lastOwnerRefFormID;

								// Fork-before-write: if this material instance is already owned
								// by a different ref whose MATO payload differs from the incoming
								// one, clone it so we don't contaminate the previous owner's
								// geometry.  Use pointer identity: GetPBRMaterialObjectData
								// returns stable addresses into pbrMaterialObjects, so two
								// different MATOs always produce different pointers regardless of
								// whether their individual fields (baseColorScale, roughness,
								// specularLevel, glint) happen to match.
								const bool wouldContaminate =
									(prevOwnerRefID != 0) &&
									(prevOwnerRefID != ref->GetFormID()) &&
									(ext.materialObjectData != pbrData);

								BSLightingShaderMaterialPBR* targetMat = material;

								if (wouldContaminate) {
									{
										BSLightingShaderMaterialPBR srcMaterial;
										srcMaterial.CopyMembers(material);
										shaderProperty->SetMaterial(&srcMaterial, true);
									}
									targetMat = static_cast<BSLightingShaderMaterialPBR*>(shaderProperty->material);
									if (!targetMat) {
										logger::warn("[TruePBR] failed to clone PBR material for ref {:08X}; skipping to avoid contamination", ref->GetFormID());
										return RE::BSVisit::BSVisitControl::kContinue;
									}
								}

								targetMat->ApplyMaterialObjectData(*pbrData);
								std::lock_guard extLock(BSLightingShaderMaterialPBR::AllMutex);
								auto& targetExt = BSLightingShaderMaterialPBR::GetExtensions(targetMat);
								targetExt.materialObjectData = pbrData;
								targetExt.lastOwnerRefFormID = ref->GetFormID();
							}
						} else if (shaderProperty->GetMaterialType() == RE::BSShaderMaterial::Type::kLighting && !TruePBR::IsPBRShaderProperty(shaderProperty)) {
							// Vanilla materials can be shared by unrelated statics. Tag only the geometry in this clone.
							const auto& key = truePBR->GetMaterialObjectKey();
							if (!tag)
								tag.reset(RE::NiIntegerExtraData::Create(key, pbrData->bindingIndex));
							geometry->RemoveExtraData(key);
							geometry->AddExtraData(tag.get());
						}
					}

					return RE::BSVisit::BSVisitControl::kContinue;
				});
			}
		}
		return result;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BGSTextureSet_ToShaderTextureSet
{
	static RE::BSShaderTextureSet* thunk(RE::BGSTextureSet* textureSet)
	{
		auto truePBR = &globals::features::truePBR;
		truePBR->currentTextureSet = textureSet;

		return func(textureSet);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSLightingShaderProperty_OnLoadTextureSet
{
	static void thunk(RE::BSLightingShaderProperty* property, void* a2)
	{
		func(property, a2);

		auto truePBR = &globals::features::truePBR;
		truePBR->currentTextureSet = nullptr;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct PBR_TESObjectLAND_SetupMaterial
{
	static bool thunk(RE::TESObjectLAND* land)
	{
		bool vanillaResult = func(land);

		if (globals::features::truePBR.TESObjectLAND_SetupMaterial(land)) {
			return true;
		}

		return vanillaResult;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

void TruePBR::PostPostLoad()
{
	logger::info("[TruePBR] Hooking BGSTextureSet");
	stl::detour_thunk<BGSTextureSet_ToShaderTextureSet>(REL::RelocationID(20905, 21361));

	logger::info("[TruePBR] Hooking BSLightingShaderProperty");
	stl::write_vfunc<0x18, BSLightingShaderProperty_LoadBinary>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_vfunc<0x1E, BSLightingShaderProperty_PostLinkObject>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::detour_thunk<BSLightingShaderProperty_OnLoadTextureSet>(REL::RelocationID(99865, 106510));

	logger::info("[TruePBR] Hooking TESLandTexture");
	stl::write_vfunc<0x32, TESForm_GetFormEditorID>(RE::VTABLE_TESLandTexture[0]);
	stl::write_vfunc<0x32, TESForm_GetFormEditorID>(RE::VTABLE_BGSTextureSet[0]);
	stl::write_vfunc<0x32, TESForm_GetFormEditorID>(RE::VTABLE_BGSMaterialObject[0]);
	stl::write_vfunc<0x32, TESForm_GetFormEditorID>(RE::VTABLE_BGSLightingTemplate[0]);
	stl::write_vfunc<0x32, TESForm_GetFormEditorID>(RE::VTABLE_TESWeather[0]);

	logger::info("[TruePBR] Hooking BSTempEffectSimpleDecal");
	stl::detour_thunk<BSTempEffectSimpleDecal_SetupGeometry>(REL::RelocationID(29253, 30108));

	logger::info("[TruePBR] Hooking BSTempEffectGeometryDecal");
	stl::write_vfunc<0x25, BSTempEffectGeometryDecal_Initialize>(RE::VTABLE_BSTempEffectGeometryDecal[0]);

	logger::info("[TruePBR] Hooking TESObjectSTAT");
	stl::write_vfunc<0x4A, TESBoundObject_Clone3D>(RE::VTABLE_TESObjectSTAT[0]);

	logger::info("[TruePBR] Hooking TESObjectLAND");
	stl::detour_thunk<PBR_TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));
}

void TruePBR::DataLoaded()
{
	defaultPbrLandTextureSet = RE::TESForm::LookupByEditorID<RE::BGSTextureSet>("DefaultPBRLand");
	SetupDefaultPBRLandTextureSet();
}

void TruePBR::FormsUnloading()
{
	if (defaultLandTextureSetReplaced) {
		if (auto* defaultLandTexture = GetDefaultLandTexture(); defaultLandTexture && defaultLandTexture->textureSet == defaultPbrLandTextureSet)
			defaultLandTexture->textureSet = vanillaLandTextureSet;
	}
	defaultLandTextureSetReplaced = false;
	defaultPbrLandTextureSet = nullptr;
}

void TruePBR::FormsReloaded()
{
	DataLoaded();
}

void TruePBR::SetupDefaultPBRLandTextureSet()
{
	if (!defaultLandTextureSetReplaced && defaultPbrLandTextureSet != nullptr) {
		if (auto* defaultLandTexture = GetDefaultLandTexture()) {
			logger::info("[TruePBR] replacing default land texture set record with {}", defaultPbrLandTextureSet->GetFormEditorID());
			vanillaLandTextureSet = defaultLandTexture->textureSet;
			defaultLandTexture->textureSet = defaultPbrLandTextureSet;
			defaultLandTextureSetReplaced = true;
		}
	}
}
