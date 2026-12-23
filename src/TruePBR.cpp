#include "TruePBR.h"
#include "Snapshot/EngineReads.h"

#include "EnginePorts/Engine.h"
#include "Features/DrawcallLimitFix.h"

#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"
#include "TruePBR/ORGGlintsNoise.h"

#include "Features/InteriorSun.h"
#include "Features/LinearLighting.h"
#include "Hooks.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "I18n/I18n.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugSection.h"
#include "Utils/EditorIDCache.h"
#include "Utils/NativeHooks.h"
#include "Utils/UI.h"
#include "Utils/VersionedRelocation.h"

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

#define CHECK_PBR_TEXTURE(textureName)                                                                         \
	if (!(pbrMaterial->textureName)) {                                                                         \
		logger::warn("[TruePBR] {} missing {}; treating as nonPBR", pbrMaterial->inputFilePath, #textureName); \
		return false;                                                                                          \
	}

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
				std::lock_guard lock(BSLightingShaderMaterialPBR::AllMutex);
				for (auto& [material, extensions] : BSLightingShaderMaterialPBR::All) {
					if (extensions.textureSetData == selectedPbrTextureSet) {
						material->ApplyTextureSetData(*extensions.textureSetData);
					}
				}
				std::lock_guard landscapeLock(BSLightingShaderMaterialPBRLandscape::AllMutex);
				for (auto& [material, textureSets] : BSLightingShaderMaterialPBRLandscape::All) {
					for (uint32_t textureSetIndex = 0; textureSetIndex < BSLightingShaderMaterialPBRLandscape::NumTiles; ++textureSetIndex) {
						if (textureSets[textureSetIndex] == selectedPbrTextureSet) {
							SetupPBRLandscapeTextureParameters(*material, *textureSets[textureSetIndex], textureSetIndex);
						}
					}
				}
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
				UpdateMaterialObjectBinding(selectedPbrMaterialObjectName, *selectedPbrMaterialObject);
				std::lock_guard lock(BSLightingShaderMaterialPBR::AllMutex);
				for (auto& [material, extensions] : BSLightingShaderMaterialPBR::All) {
					if (extensions.materialObjectData == selectedPbrMaterialObject) {
						material->ApplyMaterialObjectData(*extensions.materialObjectData);
					}
				}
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

void TruePBR::SetupResources()
{
	SetupTextureSetData();
	// Live materials and geometries retain their config pointers and indices across renderer setup.
	if (pbrMaterialObjects.empty())
		SetupMaterialObjectData();

	for (const auto& [editorId, data] : pbrMaterialObjects) {
		if (!hybridMaterialBuffers[data.bindingIndex])
			UpdateMaterialObjectBinding(editorId, data);
	}
}

void TruePBR::Prepass()
{
	SetupDefaultPBRLandTextureSet();

	auto context = globals::d3d::context;
	// On the ORG path the noise is filled at the EarlyPrepass anchor. Until that run was submitted nothing is bound, so no draw reads
	// the texture unfilled.
	const auto& orgNoise = ORGGlintsNoise::Get();
	ID3D11ShaderResourceView* srv = nullptr;
	if (orgNoise.IsActive())
		srv = orgNoise.NoiseSRV();
	else {
		if (!glintsNoiseTexture)
			SetupGlintsTexture();
		srv = glintsNoiseTexture->srv.get();
	}
	context->PSSetShaderResources(20, 1, &srv);
}

void TruePBR::PostSetupResources()
{
	ORGGlintsNoise::Get().Setup();
}

void TruePBR::ClearShaderCache()
{
	ORGGlintsNoise::Get().ClearShaderCache();
}

ID3D11ShaderResourceView* TruePBR::GlintsNoiseSRV() const
{
	if (auto* srv = ORGGlintsNoise::Get().NoiseSRV())
		return srv;
	return glintsNoiseTexture ? glintsNoiseTexture->srv.get() : nullptr;
}

void TruePBR::SetupGlintsTexture()
{
	constexpr uint noiseTexSize = 128;

	D3D11_TEXTURE2D_DESC tex_desc{
		.Width = noiseTexSize,
		.Height = noiseTexSize,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
		.SampleDesc = { .Count = 1, .Quality = 0 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		.CPUAccessFlags = 0,
		.MiscFlags = 0
	};
	D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {
		.Format = tex_desc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = {
			.MostDetailedMip = 0,
			.MipLevels = 1 }
	};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {
		.Format = tex_desc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MipSlice = 0 }
	};

	// The ORG path's texture has the same name (kNoiseId is a literal, so its data is terminated).
	glintsNoiseTexture = eastl::make_unique<Texture2D>(tex_desc, ORGGlintsNoise::kNoiseId.data());
	glintsNoiseTexture->CreateSRV(srv_desc);
	glintsNoiseTexture->CreateUAV(uav_desc);

	// Compile
	auto noiseGenProgram = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\Common\\Glints\\noisegen.cs.hlsl", {}, "cs_5_0"));
	if (!noiseGenProgram) {
		logger::error("Failed to compile glints noise generation shader!");
		return;
	}

	// Generate the noise
	{
		auto context = globals::d3d::context;

		struct OldState
		{
			ID3D11ComputeShader* shader;
			ID3D11UnorderedAccessView* uav[1];
			ID3D11ClassInstance* instance;
			UINT numInstances;
		};

		OldState newer{}, old{};
		context->CSGetShader(&old.shader, &old.instance, &old.numInstances);
		context->CSGetUnorderedAccessViews(0, ARRAYSIZE(old.uav), old.uav);

		{
			newer.uav[0] = glintsNoiseTexture->uav.get();
			context->CSSetShader(noiseGenProgram, nullptr, 0);
			context->CSSetUnorderedAccessViews(0, ARRAYSIZE(newer.uav), newer.uav, nullptr);
			context->Dispatch((noiseTexSize + 31) >> 5, (noiseTexSize + 31) >> 5, 1);
		}

		context->CSSetShader(old.shader, &old.instance, old.numInstances);
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(old.uav), old.uav, nullptr);

		// Release COM objects to prevent memory leaks
		if (old.shader)
			old.shader->Release();
		for (auto& uav : old.uav) {
			if (uav)
				uav->Release();
		}
	}

	noiseGenProgram->Release();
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

void TruePBR::ReloadTextureSetData()
{
	if (enableVerboseJsonLogging) {
		logger::info("[TruePBR] reloading PBR texture set configs");
	}

	PNState::ReadPBRRecordConfigs("Data\\PBRTextureSets", [this](const std::string& editorId, const json& config) {
		try {
			if (auto it = pbrTextureSets.find(editorId); it != pbrTextureSets.cend()) {
				it->second = config;
			}
			return true;
		} catch (const std::exception& e) {
			logger::error("Failed to deserialize config for {}: {}.", editorId, e.what());
			return false;
		} }, enableVerboseJsonLogging);

	std::lock_guard lock(BSLightingShaderMaterialPBR::AllMutex);
	for (const auto& [material, extensions] : BSLightingShaderMaterialPBR::All) {
		if (extensions.textureSetData != nullptr) {
			material->ApplyTextureSetData(*extensions.textureSetData);
		}
	}
	std::lock_guard landscapeLock(BSLightingShaderMaterialPBRLandscape::AllMutex);
	for (const auto& [material, textureSets] : BSLightingShaderMaterialPBRLandscape::All) {
		for (uint32_t textureSetIndex = 0; textureSetIndex < BSLightingShaderMaterialPBRLandscape::NumTiles; ++textureSetIndex) {
			if (textureSets[textureSetIndex] != nullptr) {
				SetupPBRLandscapeTextureParameters(*material, *textureSets[textureSetIndex], textureSetIndex);
			}
		}
	}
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

bool TruePBR::IsHybridPass(uint32_t technique) const
{
	constexpr auto mask = static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::ProjectedUV) | PassPbrMato;
	return (technique & mask) == mask;
}

const RE::BSFixedString& TruePBR::GetMaterialObjectKey() const
{
	static const RE::BSFixedString key(kMaterialObjectKey);
	return key;
}

ID3D11Buffer* TruePBR::GetHybridMaterialBuffer(const RE::BSGeometry* geometry) const
{
	if (geometry && !hybridMaterialBuffers.empty()) {
		const auto* extra = geometry->GetExtraData(GetMaterialObjectKey());
		if (extra && extra->GetRTTI() == globals::rtti::NiIntegerExtraDataRTTI.get()) {
			const auto index = static_cast<size_t>(static_cast<const RE::NiIntegerExtraData*>(extra)->value);
			if (index < hybridMaterialBuffers.size() && hybridMaterialBuffers[index])
				return hybridMaterialBuffers[index]->CB();
		}
	}
	return nullptr;
}

void TruePBR::UpdateMaterialObjectBinding(std::string_view editorId, const PBRMaterialObjectData& data)
{
	const auto& g = data.glintParameters;
	const HybridMaterial constants{ data.baseColorScale, data.roughness, data.specularLevel, g.enabled, {},
		{ g.screenSpaceScale, 40.f - g.logMicrofacetDensity, g.microfacetRoughness, g.densityRandomization } };
	if (RenderGraph::Engine::GraphMode()) {
		const auto held = hybridMaterials.load();
		auto next = held ? std::make_shared<HybridMaterials>(*held) : std::make_shared<HybridMaterials>();
		next->resize(pbrMaterialObjects.size());
		(*next)[data.bindingIndex] = constants;
		hybridMaterials.store(std::move(next));
		return;
	}
	auto& binding = hybridMaterialBuffers[data.bindingIndex];
	try {
		if (binding) {
			binding->Update(constants);
			return;
		}

		// A non-null slot makes the pass eligible for hybrid lighting. Publish only after the first upload.
		auto buffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<HybridMaterial>(), "TruePBR::HybridMaterialObject");
		buffer->Update(constants);
		binding = std::move(buffer);
	} catch (const std::exception& e) {
		logger::warn("[TruePBR] Failed to upload hybrid material object {}: {}", editorId, e.what());
	}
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

	hybridMaterialBuffers.resize(pbrMaterialObjects.size());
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
	auto shaderCache = globals::shaderCache;
	if (shader->shaderType == RE::BSShader::Type::Lighting) {
		const auto pixelPermutations = Permutations::GeneratePBRLightingPixelPermutations();
		for (auto descriptor : pixelPermutations) {
			auto vertexShaderDesriptor = descriptor;
			auto pixelShaderDescriptor = descriptor;
			state->ModifyShaderLookup(*shader, vertexShaderDesriptor, pixelShaderDescriptor);
			std::ignore = shaderCache->GetPixelShader(*shader, pixelShaderDescriptor, true);
		}
	} else if (shader->shaderType == RE::BSShader::Type::Utility) {
		for (auto descriptor : Permutations::GeneratePBRUtilityPixelPermutations()) {
			std::ignore = shaderCache->GetPixelShader(*shader, descriptor, true);
		}
	}
}

struct ExtendedRendererState
{
	static constexpr uint32_t NumPSTextures = TruePBR::NumExtendedTextures;
	static constexpr uint32_t FirstPSTexture = TruePBR::FirstExtendedTexture;

	uint32_t PSResourceModifiedBits = 0;
	std::array<ID3D11ShaderResourceView*, NumPSTextures> PSTexture;

	void SetPSTexture(size_t textureIndex, RE::BSGraphics::Texture* newTexture)
	{
		// Bound on the raw context: an engine texture's tripwire handle goes as the D3D11 view it wraps.
		ID3D11ShaderResourceView* resourceView = newTexture ? RenderGraph::Engine::Tripwire::Unwrap(newTexture->resourceView) : nullptr;
		//if (PSTexture[textureIndex] != resourceView)
		{
			PSTexture[textureIndex] = resourceView;
			PSResourceModifiedBits |= (1 << textureIndex);
		}
	}

	ExtendedRendererState()
	{
		std::fill(PSTexture.begin(), PSTexture.end(), nullptr);
	}
} extendedRendererState;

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

static bool IsPBRShaderProperty(const RE::BSShaderProperty* property)
{
	// A plugin can swap a PBR property's material for a vanilla one with the same feature and leave the flag set.
	const auto* material = property->material;
	return property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting) &&
	       (IsMaterialOfType<BSLightingShaderMaterialPBR>(material) || IsMaterialOfType<BSLightingShaderMaterialPBRLandscape>(material));
}

/** @brief False when BSLightingShader_SetupMaterial would cast the material to the other PBR class; vanilla picks the technique from property flags. */
static bool PBRMaterialMatchesTechnique(SIE::ShaderCache::LightingShaderTechniques technique, bool landscapeMaterial)
{
	using enum SIE::ShaderCache::LightingShaderTechniques;
	if (technique == MTLand || technique == MTLandLODBlend) {
		return landscapeMaterial;
	}
	if (technique == None || technique == TreeAnim) {
		return !landscapeMaterial;
	}
	return true;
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
		if (!IsPBRShaderProperty(property)) {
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

struct BSLightingShaderProperty_GetRenderPasses
{
	static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, std::uint32_t renderFlags, RE::BSShaderAccumulator* accumulator)
	{
		auto renderPasses = func(property, geometry, renderFlags, accumulator);
		if (renderPasses == nullptr) {
			return renderPasses;
		}

		const auto issEnabledAndInteriorWithSun = globals::features::interiorSun.loaded && globals::features::interiorSun.isInteriorWithSun;

		const bool isPbr = IsPBRShaderProperty(property);
		const bool isPbrLandscape = isPbr && IsMaterialOfType<BSLightingShaderMaterialPBRLandscape>(property->material);
		const bool hybrid = !isPbr && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kProjectedUV) &&
		                    globals::features::truePBR.GetHybridMaterialBuffer(geometry);

		auto currentPass = renderPasses->head;
		while (currentPass != nullptr) {
			if (currentPass->shader->shaderType == RE::BSShader::Type::Lighting) {
				auto lightingTechnique = currentPass->passEnum - SIE::ShaderCache::LightingTechniqueStart;
				auto lightingFlags = lightingTechnique & ~(~0u << 24);
				auto lightingType = SIE::ShaderCache::GetLightingPassTechnique(currentPass->passEnum);
				lightingFlags &= ~(static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::TruePbr) | TruePBR::PassPbrMato);
				if (isPbr && PBRMaterialMatchesTechnique(lightingType, isPbrLandscape)) {
					lightingFlags |= static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::TruePbr);
					lightingFlags &= ~static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::Specular);
					if (isPbrLandscape) {
						auto* material = static_cast<BSLightingShaderMaterialPBRLandscape*>(property->material);
						if (material->HasGlint()) {
							lightingFlags |= static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::AnisoLighting);
						}
					} else {
						auto* material = static_cast<BSLightingShaderMaterialPBR*>(property->material);
						if (material->glintParameters.enabled || (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kProjectedUV) && material->projectedMaterialGlintParameters.enabled)) {
							lightingFlags |= static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::AnisoLighting);
						}
					}
				} else if (hybrid && (lightingFlags & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::ProjectedUV))) {
					using enum SIE::ShaderCache::LightingShaderTechniques;
					// Parallax and multilayer techniques use the projection texture slots themselves.
					if (lightingType == None || lightingType == Glowmap || lightingType == Envmap || lightingType == TreeAnim ||
						lightingType == LODObjects || lightingType == LODObjectHD)
						lightingFlags |= TruePBR::PassPbrMato;
				}

				if (issEnabledAndInteriorWithSun)
					lightingFlags |= static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::ShadowDir) | static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::DefShadow);

				lightingTechnique = (static_cast<uint32_t>(lightingType) << 24) | lightingFlags;
				currentPass->passEnum = lightingTechnique + SIE::ShaderCache::LightingTechniqueStart;
			}
			currentPass = currentPass->next;
		}

		return renderPasses;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSLightingShaderProperty_GetRenderPasses_LocalMap
{
	static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, std::uint32_t renderFlags, RE::BSShaderAccumulator* accumulator)
	{
		auto renderPasses = func(property, geometry, renderFlags, accumulator);
		if (renderPasses == nullptr || !IsPBRShaderProperty(property)) {
			return renderPasses;
		}

		for (auto* pass = renderPasses->head; pass != nullptr; pass = pass->next) {
			if (pass->shader->shaderType == RE::BSShader::Type::Utility) {
				constexpr uint32_t UtilityTechniqueStart = 0x2B;
				auto utilityTechnique = pass->passEnum - UtilityTechniqueStart;
				if (utilityTechnique & static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderBaseTexture)) {
					utilityTechnique |= static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::TruePbr);
					pass->passEnum = utilityTechnique + UtilityTechniqueStart;
				}
			}
		}

		return renderPasses;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

static bool HasDisplacementTexture(const BSLightingShaderMaterialPBR* material)
{
	return material->displacementTexture != nullptr &&
	       material->displacementTexture != CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack;
}

/** @brief True when slot 4 green is explicitly enabled and its texture is available. */
static bool HasFuzzRoughnessTexture(const BSLightingShaderMaterialPBR* material)
{
	if (!material->fuzzRoughnessTexture || material->displacementTexture == CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack) {
		return false;
	}

	const auto* texture = material->displacementTexture.get();
	return texture != nullptr && texture->rendererTexture != nullptr && texture->rendererTexture->resourceView != nullptr;
}

bool TruePBR::BSLightingShader_SetupMaterial(RE::BSLightingShader* shader, RE::BSLightingShaderMaterialBase const* material)
{
	using enum SIE::ShaderCache::LightingShaderTechniques;

	const auto& lightingPSConstants = ShaderConstants::LightingPS::Get();

	auto lightingFlags = shader->currentRawTechnique & ~(~0u << 24);
	auto lightingType = SIE::ShaderCache::GetLightingTechnique(shader->currentRawTechnique);
	if (!(lightingType == LODLand || lightingType == LODLandNoise) && (lightingFlags & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::TruePbr))) {
		auto shadowState = CS_ENGINE_READ(ShadowState, CapturePoint, globals::game::shadowState);
		auto renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);
		auto graphicsState = CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState);
		auto smState = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState);

		RE::BSGraphics::Renderer::PrepareVSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
		RE::BSGraphics::Renderer::PreparePSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);

		if (lightingType == MTLand || lightingType == MTLandLODBlend) {
			auto* pbrMaterial = static_cast<const BSLightingShaderMaterialPBRLandscape*>(material);

			constexpr size_t NormalStartIndex = 7;

			// Every tile's slots are bound, a missing texture by the default the material would have been given
			// (ReceiveValuesFromRootMaterial): a slot left alone keeps whatever the previous draw bound, so the
			// result would depend on the order the landscape passes are drawn in.
			const auto& stateData = graphicsState->GetRuntimeData();
			const auto orDefault = [](const RE::NiPointer<RE::NiSourceTexture>& a_texture, const RE::NiPointer<RE::NiSourceTexture>& a_default) {
				const auto& texture = a_texture != nullptr ? a_texture : a_default;
				return texture != nullptr ? texture->rendererTexture : nullptr;
			};
			for (uint32_t textureIndex = 0; textureIndex < BSLightingShaderMaterialPBRLandscape::NumTiles; ++textureIndex) {
				shadowState->SetPSTexture(textureIndex, orDefault(pbrMaterial->landscapeBaseColorTextures[textureIndex], stateData.defaultTextureBlack));
				shadowState->SetPSTextureAddressMode(textureIndex, RE::BSGraphics::TextureAddressMode::kWrapSWrapT);
				shadowState->SetPSTextureFilterMode(textureIndex, RE::BSGraphics::TextureFilterMode::kAnisotropic);
				const uint32_t normalTextureIndex = NormalStartIndex + textureIndex;
				shadowState->SetPSTexture(normalTextureIndex, orDefault(pbrMaterial->landscapeNormalTextures[textureIndex], stateData.defaultTextureNormalMap));
				shadowState->SetPSTextureAddressMode(normalTextureIndex, RE::BSGraphics::TextureAddressMode::kWrapSWrapT);
				shadowState->SetPSTextureFilterMode(normalTextureIndex, RE::BSGraphics::TextureFilterMode::kAnisotropic);
				extendedRendererState.SetPSTexture(textureIndex, orDefault(pbrMaterial->landscapeDisplacementTextures[textureIndex], stateData.defaultTextureBlack));
				extendedRendererState.SetPSTexture(BSLightingShaderMaterialPBRLandscape::NumTiles + textureIndex,
					orDefault(pbrMaterial->landscapeRMAOSTextures[textureIndex], stateData.defaultTextureWhite));
			}

			if (pbrMaterial->terrainOverlayTexture != nullptr) {
				shadowState->SetPSTexture(13, pbrMaterial->terrainOverlayTexture->rendererTexture);
				shadowState->SetPSTextureAddressMode(13, RE::BSGraphics::TextureAddressMode::kClampSClampT);
				shadowState->SetPSTextureFilterMode(13, RE::BSGraphics::TextureFilterMode::kAnisotropic);
			}

			if (pbrMaterial->terrainNoiseTexture != nullptr) {
				shadowState->SetPSTexture(15, pbrMaterial->terrainNoiseTexture->rendererTexture);
				shadowState->SetPSTextureAddressMode(15, RE::BSGraphics::TextureAddressMode::kWrapSWrapT);
				shadowState->SetPSTextureFilterMode(15, RE::BSGraphics::TextureFilterMode::kBilinear);
			}

			{
				uint32_t flags = 0;
				for (uint32_t textureIndex = 0; textureIndex < BSLightingShaderMaterialPBRLandscape::NumTiles; ++textureIndex) {
					if (pbrMaterial->isPbr[textureIndex]) {
						flags |= (1 << textureIndex);
						if (pbrMaterial->landscapeDisplacementTextures[textureIndex] != nullptr && pbrMaterial->landscapeDisplacementTextures[textureIndex] != graphicsState->GetRuntimeData().defaultTextureBlack) {
							flags |= (1 << (BSLightingShaderMaterialPBRLandscape::NumTiles + textureIndex));
						}
						if (pbrMaterial->glintParameters[textureIndex].enabled) {
							flags |= (1 << (2 * BSLightingShaderMaterialPBRLandscape::NumTiles + textureIndex));
						}
					}
				}
				shadowState->SetPSConstant(flags, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.PBRFlags);
			}

			{
				const size_t PBRParamsStartIndex = lightingPSConstants.PBRParams1;
				const size_t GlintParametersStartIndex = lightingPSConstants.LandscapeTexture1GlintParameters;

				for (uint32_t textureIndex = 0; textureIndex < BSLightingShaderMaterialPBRLandscape::NumTiles; ++textureIndex) {
					std::array<float, 3> PBRParams{};
					PBRParams[0] = pbrMaterial->roughnessScales[textureIndex];
					PBRParams[1] = pbrMaterial->displacementScales[textureIndex];
					PBRParams[2] = pbrMaterial->specularLevels[textureIndex];
					shadowState->SetPSConstant(PBRParams, RE::BSGraphics::ConstantGroupLevel::PerMaterial, PBRParamsStartIndex + textureIndex);

					std::array<float, 4> glintParameters{};
					glintParameters[0] = pbrMaterial->glintParameters[textureIndex].screenSpaceScale;
					glintParameters[1] = 40.f - pbrMaterial->glintParameters[textureIndex].logMicrofacetDensity;
					glintParameters[2] = pbrMaterial->glintParameters[textureIndex].microfacetRoughness;
					glintParameters[3] = pbrMaterial->glintParameters[textureIndex].densityRandomization;
					shadowState->SetPSConstant(glintParameters, RE::BSGraphics::ConstantGroupLevel::PerMaterial, GlintParametersStartIndex + textureIndex);
				}
			}

			{
				std::array<float, 4> lodTexParams{};
				lodTexParams[0] = pbrMaterial->terrainTexOffsetX;
				lodTexParams[1] = pbrMaterial->terrainTexOffsetY;
				lodTexParams[2] = 1.f;
				lodTexParams[3] = pbrMaterial->terrainTexFade;
				shadowState->SetPSConstant(lodTexParams, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.LODTexParams);
			}
		} else if (lightingType == None || lightingType == TreeAnim) {
			auto* pbrMaterial = static_cast<const BSLightingShaderMaterialPBR*>(material);
			CHECK_PBR_TEXTURE(diffuseTexture);
			CHECK_PBR_TEXTURE(normalTexture);
			CHECK_PBR_TEXTURE(rmaosTexture);
			if (pbrMaterial->diffuseRenderTargetSourceIndex != -1) {
				shadowState->SetPSTexture(0, renderer->GetRuntimeData().renderTargets[pbrMaterial->diffuseRenderTargetSourceIndex]);
			} else {
				shadowState->SetPSTexture(0, pbrMaterial->diffuseTexture->rendererTexture);
			}
			shadowState->SetPSTextureAddressMode(0, static_cast<RE::BSGraphics::TextureAddressMode>(pbrMaterial->textureClampMode));
			shadowState->SetPSTextureFilterMode(0, RE::BSGraphics::TextureFilterMode::kAnisotropic);

			shadowState->SetPSTexture(1, pbrMaterial->normalTexture->rendererTexture);
			shadowState->SetPSTextureAddressMode(1, static_cast<RE::BSGraphics::TextureAddressMode>(pbrMaterial->textureClampMode));
			shadowState->SetPSTextureFilterMode(1, RE::BSGraphics::TextureFilterMode::kAnisotropic);

			shadowState->SetPSTexture(5, pbrMaterial->rmaosTexture->rendererTexture);
			shadowState->SetPSTextureAddressMode(5, static_cast<RE::BSGraphics::TextureAddressMode>(pbrMaterial->textureClampMode));
			shadowState->SetPSTextureFilterMode(5, RE::BSGraphics::TextureFilterMode::kAnisotropic);

			stl::enumeration<PBRShaderFlags> shaderFlags;
			if (!pbrMaterial->pbrFlags.any(PBRFlags::TwoLayer, PBRFlags::HairMarschner)) {
				if (pbrMaterial->pbrFlags.any(PBRFlags::ThinSurface)) {
					shaderFlags.set(PBRShaderFlags::ThinSurface);
				}
				if (pbrMaterial->pbrFlags.any(PBRFlags::Foliage)) {
					shaderFlags.set(PBRShaderFlags::Foliage);
				}
			}
			const auto& thinSurfaceParams = pbrMaterial->GetThinSurfaceParameters();
			std::array<float, 4> lightingEffectParams{ pbrMaterial->GetSubsurfaceBalance(), thinSurfaceParams[0], thinSurfaceParams[1], thinSurfaceParams[2] };
			shadowState->SetPSConstant(lightingEffectParams, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.LightingEffectParams);
			if (pbrMaterial->pbrFlags.any(PBRFlags::TwoLayer)) {
				shaderFlags.set(PBRShaderFlags::TwoLayer);
				if (pbrMaterial->pbrFlags.any(PBRFlags::InterlayerParallax)) {
					shaderFlags.set(PBRShaderFlags::InterlayerParallax);
				}
				if (pbrMaterial->pbrFlags.any(PBRFlags::CoatNormal)) {
					shaderFlags.set(PBRShaderFlags::CoatNormal);
				}
				if (pbrMaterial->pbrFlags.any(PBRFlags::ColoredCoat)) {
					shaderFlags.set(PBRShaderFlags::ColoredCoat);
				}

				std::array<float, 4> PBRParams2{};
				PBRParams2[0] = pbrMaterial->GetCoatColor().red;
				PBRParams2[1] = pbrMaterial->GetCoatColor().green;
				PBRParams2[2] = pbrMaterial->GetCoatColor().blue;
				PBRParams2[3] = pbrMaterial->GetCoatStrength();
				shadowState->SetPSConstant(PBRParams2, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.PBRParams2);

				std::array<float, 4> PBRParams3{};
				PBRParams3[0] = pbrMaterial->GetCoatRoughness();
				PBRParams3[1] = pbrMaterial->GetCoatSpecularLevel();
				shadowState->SetPSConstant(PBRParams3, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.MultiLayerParallaxData);
			} else if (pbrMaterial->pbrFlags.any(PBRFlags::HairMarschner)) {
				shaderFlags.set(PBRShaderFlags::HairMarschner);
			} else {
				if (pbrMaterial->pbrFlags.any(PBRFlags::Subsurface)) {
					shaderFlags.set(PBRShaderFlags::Subsurface);

					std::array<float, 4> PBRParams2{};
					PBRParams2[0] = pbrMaterial->GetSubsurfaceColor().red;
					PBRParams2[1] = pbrMaterial->GetSubsurfaceColor().green;
					PBRParams2[2] = pbrMaterial->GetSubsurfaceColor().blue;
					PBRParams2[3] = pbrMaterial->GetSubsurfaceOpacity();
					shadowState->SetPSConstant(PBRParams2, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.PBRParams2);
				}
				if (pbrMaterial->pbrFlags.any(PBRFlags::Fuzz)) {
					shaderFlags.set(PBRShaderFlags::Fuzz);

					std::array<float, 4> PBRParams3{};
					PBRParams3[0] = pbrMaterial->GetFuzzColor().red;
					PBRParams3[1] = pbrMaterial->GetFuzzColor().green;
					PBRParams3[2] = pbrMaterial->GetFuzzColor().blue;
					PBRParams3[3] = pbrMaterial->GetFuzzWeight();
					shadowState->SetPSConstant(PBRParams3, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.MultiLayerParallaxData);
				} else {
					if (pbrMaterial->GetGlintParameters().enabled) {
						shaderFlags.set(PBRShaderFlags::Glint);

						std::array<float, 4> GlintParameters{};
						GlintParameters[0] = pbrMaterial->GetGlintParameters().screenSpaceScale;
						GlintParameters[1] = 40.f - pbrMaterial->GetGlintParameters().logMicrofacetDensity;
						GlintParameters[2] = pbrMaterial->GetGlintParameters().microfacetRoughness;
						GlintParameters[3] = pbrMaterial->GetGlintParameters().densityRandomization;
						shadowState->SetPSConstant(GlintParameters, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.MultiLayerParallaxData);
					}
					if ((lightingFlags & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::ProjectedUV)) != 0 && pbrMaterial->GetProjectedMaterialGlintParameters().enabled) {
						shaderFlags.set(PBRShaderFlags::ProjectedGlint);

						std::array<float, 4> ProjectedGlintParameters{};
						ProjectedGlintParameters[0] = pbrMaterial->GetProjectedMaterialGlintParameters().screenSpaceScale;
						ProjectedGlintParameters[1] = 40.f - pbrMaterial->GetProjectedMaterialGlintParameters().logMicrofacetDensity;
						ProjectedGlintParameters[2] = pbrMaterial->GetProjectedMaterialGlintParameters().microfacetRoughness;
						ProjectedGlintParameters[3] = pbrMaterial->GetProjectedMaterialGlintParameters().densityRandomization;
						shadowState->SetPSConstant(ProjectedGlintParameters, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.SparkleParams);
					}
				}
			}

			{
				std::array<float, 4> PBRProjectedUVParams1{};
				PBRProjectedUVParams1[0] = pbrMaterial->GetProjectedMaterialBaseColorScale()[0];
				PBRProjectedUVParams1[1] = pbrMaterial->GetProjectedMaterialBaseColorScale()[1];
				PBRProjectedUVParams1[2] = pbrMaterial->GetProjectedMaterialBaseColorScale()[2];
				PBRProjectedUVParams1[3] = pbrMaterial->GetFuzzRoughness();
				shadowState->SetPSConstant(PBRProjectedUVParams1, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.MaterialObjectRGBScale);

				std::array<float, 4> PBRProjectedUVParams2{};
				PBRProjectedUVParams2[0] = pbrMaterial->GetProjectedMaterialRoughness();
				PBRProjectedUVParams2[1] = pbrMaterial->GetProjectedMaterialSpecularLevel();
				shadowState->SetPSConstant(PBRProjectedUVParams2, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.ParallaxOccData);
			}

			const bool hasEmissive = pbrMaterial->emissiveTexture != nullptr && pbrMaterial->emissiveTexture != graphicsState->GetRuntimeData().defaultTextureBlack;
			if (hasEmissive) {
				shadowState->SetPSTexture(6, pbrMaterial->emissiveTexture->rendererTexture);
				shadowState->SetPSTextureAddressMode(6, static_cast<RE::BSGraphics::TextureAddressMode>(pbrMaterial->textureClampMode));
				shadowState->SetPSTextureFilterMode(6, RE::BSGraphics::TextureFilterMode::kAnisotropic);

				shaderFlags.set(PBRShaderFlags::HasEmissive);
			}

			if (HasDisplacementTexture(pbrMaterial)) {
				shadowState->SetPSTexture(4, pbrMaterial->displacementTexture->rendererTexture);
				shadowState->SetPSTextureAddressMode(4, static_cast<RE::BSGraphics::TextureAddressMode>(pbrMaterial->textureClampMode));
				shadowState->SetPSTextureFilterMode(4, RE::BSGraphics::TextureFilterMode::kAnisotropic);

				shaderFlags.set(PBRShaderFlags::HasDisplacement);
			}

			const bool hasFeaturesTexture0 = pbrMaterial->featuresTexture0 != nullptr && pbrMaterial->featuresTexture0 != graphicsState->GetRuntimeData().defaultTextureWhite;
			if (hasFeaturesTexture0) {
				shadowState->SetPSTexture(12, pbrMaterial->featuresTexture0->rendererTexture);
				shadowState->SetPSTextureAddressMode(12, static_cast<RE::BSGraphics::TextureAddressMode>(pbrMaterial->textureClampMode));
				shadowState->SetPSTextureFilterMode(12, RE::BSGraphics::TextureFilterMode::kAnisotropic);

				shaderFlags.set(PBRShaderFlags::HasFeaturesTexture0);
			}

			const bool hasFeaturesTexture1 = pbrMaterial->featuresTexture1 != nullptr && pbrMaterial->featuresTexture1 != graphicsState->GetRuntimeData().defaultTextureWhite;
			if (hasFeaturesTexture1) {
				shadowState->SetPSTexture(9, pbrMaterial->featuresTexture1->rendererTexture);
				shadowState->SetPSTextureAddressMode(9, static_cast<RE::BSGraphics::TextureAddressMode>(pbrMaterial->textureClampMode));
				shadowState->SetPSTextureFilterMode(9, RE::BSGraphics::TextureFilterMode::kAnisotropic);

				shaderFlags.set(PBRShaderFlags::HasFeaturesTexture1);
			}

			if (shaderFlags.any(PBRShaderFlags::Fuzz) && HasFuzzRoughnessTexture(pbrMaterial)) {
				shaderFlags.set(PBRShaderFlags::HasFuzzRoughnessTexture);
			}

			{
				shadowState->SetPSConstant(shaderFlags, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.PBRFlags);
			}

			{
				std::array<float, 3> PBRParams1{};
				PBRParams1[0] = pbrMaterial->GetRoughnessScale();
				PBRParams1[1] = pbrMaterial->GetDisplacementScale();
				PBRParams1[2] = pbrMaterial->GetSpecularLevel();
				shadowState->SetPSConstant(PBRParams1, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.PBRParams1);
			}
		}

		{
			const uint32_t bufferIndex = smState->textureTransformCurrentBuffer;

			std::array<float, 4> texCoordOffsetScale{};
			texCoordOffsetScale[0] = material->texCoordOffset[bufferIndex].x;
			texCoordOffsetScale[1] = material->texCoordOffset[bufferIndex].y;
			texCoordOffsetScale[2] = material->texCoordScale[bufferIndex].x;
			texCoordOffsetScale[3] = material->texCoordScale[bufferIndex].y;
			shadowState->SetVSConstant(texCoordOffsetScale, RE::BSGraphics::ConstantGroupLevel::PerMaterial, 11);
		}

		if (lightingFlags & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::CharacterLight)) {
			std::array<float, 4> characterLightParams{};  // in C++, arrays will be zero-initialized
			if (smState->characterLightEnabled) {
				std::copy_n(smState->characterLightParams, 4, characterLightParams.data());
			}
			shadowState->SetPSConstant(characterLightParams, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.CharacterLightParams);
		}

		RE::BSGraphics::Renderer::FlushVSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
		RE::BSGraphics::Renderer::FlushPSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
		RE::BSGraphics::Renderer::ApplyVSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
		RE::BSGraphics::Renderer::ApplyPSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);

		return true;
	}

	return false;
}

struct BSLightingShader_SetupGeometry
{
	// Vanilla needs the point-light count in bits 3-5. Pixel lookups during setup need the pass flags there.
	static constexpr uint32_t LightCountMask = 0b111000u;
	struct Technique
	{
		uint32_t withLightCount;
		uint32_t original;

		uint32_t ForPixelLookup(uint32_t technique) const
		{
			// A projected lookup can already have unrelated flags masked or remapped by the caller.
			// Restore only the count field and the flags temporarily changed for native PBR.
			if ((technique & original & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::ProjectedUV)) != 0) {
				const auto setupMask = LightCountMask | (withLightCount ^ original);
				return (technique & ~setupMask) | (original & setupMask);
			}
			return technique == withLightCount ? original : technique;
		}
	};
	static inline thread_local Technique activeTechnique{};

	static void thunk(RE::BSLightingShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
	{
		const auto originalTechnique = shader->currentRawTechnique;

		if ((shader->currentRawTechnique & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::TruePbr)) != 0) {
			shader->currentRawTechnique |= static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::AmbientSpecular);
			shader->currentRawTechnique ^= static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::AnisoLighting);
		}

		shader->currentRawTechnique &= ~LightCountMask;
		shader->currentRawTechnique |= (std::clamp(pass->numLights - 1, 0, 7) << 3);

		const auto previous = std::exchange(activeTechnique, Technique{ shader->currentRawTechnique, originalTechnique });
		func(shader, pass, renderFlags);
		activeTechnique = previous;
		shader->currentRawTechnique = originalTechnique;
		const auto& truePBR = globals::features::truePBR;
		if (truePBR.IsHybridPass(originalTechnique)) {
			auto* buffer = truePBR.GetHybridMaterialBuffer(pass->geometry);
			globals::d3d::context->PSSetConstantBuffers(8, 1, &buffer);
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSLightingShader_GetPixelTechnique
{
	static uint32_t thunk(uint32_t rawTechnique)
	{
		const auto passTechnique = BSLightingShader_SetupGeometry::activeTechnique.ForPixelLookup(rawTechnique);

		uint32_t pixelTechnique = passTechnique & ~0b111000000u;
		if (globals::features::truePBR.IsHybridPass(passTechnique)) {
			pixelTechnique &= ~TruePBR::PassPbrMato;
			pixelTechnique |= static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::PbrMato);
		}
		if ((pixelTechnique & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::ModelSpaceNormals)) == 0) {
			pixelTechnique &= ~static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::Skinned);
		}
		pixelTechnique |= static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::VC);

		return pixelTechnique;
	}
};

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
		// Once per set: which plugin's record won and what its RMAOS and displacement slots name. A set configured as PBR
		// whose record names no RMAOS draws with the default (rough and metallic): usually a plugin overriding the record.
		static std::unordered_set<const RE::BGSTextureSet*> reported;
		static std::mutex reportedMutex;
		if (std::scoped_lock lock(reportedMutex); reported.insert(textureSet).second) {
			const auto* file = textureSet->GetFile(-1);
			// The record's TX00-TX07 are not in BSTextureSet::Texture's order: the RMAOS slot (the environment mask) is TX02, and
			// the displacement slot (height) is TX04.
			const char* rmaos = textureSet->textures[2].textureName.c_str();
			const char* displacement = textureSet->textures[4].textureName.c_str();
			const bool missing = material.landscapeRMAOSTextures[textureIndex] == nullptr;
			const auto text = fmt::format("[TruePBR] landscape PBR set '{}' (record from '{}'): RMAOS '{}'{}, displacement '{}'{}", textureSet->GetFormEditorID(),
				file ? file->GetFilename() : "?", rmaos ? rmaos : "", missing ? " (missing)" : "", displacement ? displacement : "",
				material.landscapeDisplacementTextures[textureIndex] == nullptr ? " (missing)" : "");
			if (missing)
				logger::warn("{}", text);
			else
				logger::info("{}", text);
		}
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
			const auto& stateData = CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState)->GetRuntimeData();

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

			if (CS_ENGINE_READ(Ini, CapturePoint, globals::game::bEnableLandFade)->GetBool()) {
				shaderProperty->unk108 = false;
			}

			bool noLODLandBlend = false;
			auto tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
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

			CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState)->shadowSceneNode[0]->AttachObject(geometry);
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
	const auto& stateData = CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState)->GetRuntimeData();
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
	       material->featuresTexture0 != CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState)->GetRuntimeData().defaultTextureWhite;
}

static bool HasGrassFeaturesTexture1(const BSLightingShaderMaterialPBR* material)
{
	return material->featuresTexture1 != nullptr &&
	       material->featuresTexture1 != CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState)->GetRuntimeData().defaultTextureWhite;
}

static bool HasGrassEmissive(const BSLightingShaderMaterialPBR* material)
{
	return material->emissiveTexture != nullptr &&
	       material->emissiveTexture != CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack;
}

void TruePBR::SetGrassPBRTextures(const BSLightingShaderMaterialPBR* material)
{
	auto* shadowState = CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState);
	const auto clampMode = static_cast<RE::BSGraphics::TextureAddressMode>(material->textureClampMode);

	shadowState->SetPSTexture(2, material->normalTexture->rendererTexture);
	shadowState->SetPSTextureAddressMode(2, clampMode);
	shadowState->SetPSTextureFilterMode(2, RE::BSGraphics::TextureFilterMode::kAnisotropic);
	shadowState->SetPSTexture(3, material->rmaosTexture->rendererTexture);
	shadowState->SetPSTextureAddressMode(3, clampMode);
	shadowState->SetPSTextureFilterMode(3, RE::BSGraphics::TextureFilterMode::kAnisotropic);

	if (HasGrassFeaturesTexture0(material)) {
		shadowState->SetPSTexture(4, material->featuresTexture0->rendererTexture);
		shadowState->SetPSTextureAddressMode(4, clampMode);
		shadowState->SetPSTextureFilterMode(4, RE::BSGraphics::TextureFilterMode::kAnisotropic);
	}
	if (HasGrassFeaturesTexture1(material)) {
		shadowState->SetPSTexture(5, material->featuresTexture1->rendererTexture);
		shadowState->SetPSTextureAddressMode(5, clampMode);
		shadowState->SetPSTextureFilterMode(5, RE::BSGraphics::TextureFilterMode::kAnisotropic);
	}
	if (HasGrassEmissive(material)) {
		shadowState->SetPSTexture(6, material->emissiveTexture->rendererTexture);
		shadowState->SetPSTextureAddressMode(6, clampMode);
		shadowState->SetPSTextureFilterMode(6, RE::BSGraphics::TextureFilterMode::kAnisotropic);
	}
	if (HasDisplacementTexture(material)) {
		shadowState->SetPSTexture(7, material->displacementTexture->rendererTexture);
	}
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
	const auto& linearLighting = globals::features::linearLighting;
	return {
		shaderFlags.underlying(),
		{ material->GetRoughnessScale(), material->GetSpecularLevel(), linearLighting.IsLinearLightingActive() ? linearLighting.settings.emitColorMult : 1.0f },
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
			const bool hasEmissive = pbrMaterial->emissiveTexture != nullptr && pbrMaterial->emissiveTexture != CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack;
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
			const bool hasEmissive = pbrMaterial->emissiveTexture != nullptr && pbrMaterial->emissiveTexture != CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack;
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

struct BSGrassShaderProperty_GetRenderPasses
{
	static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, std::uint32_t renderFlags, RE::BSShaderAccumulator* accumulator)
	{
		auto* renderPasses = func(property, geometry, renderFlags, accumulator);
		if (renderPasses == nullptr || !property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen) ||
			!IsMaterialOfType<BSLightingShaderMaterialPBR>(property->material)) {
			return renderPasses;
		}

		for (auto* pass = renderPasses->head; pass != nullptr; pass = pass->next) {
			if (pass->shader->shaderType == RE::BSShader::Type::Grass && pass->passEnum != 0x5C00005C) {
				pass->passEnum = 0x5C000042;
			}
		}
		return renderPasses;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSGrassShader_SetupTechnique
{
	static bool thunk(RE::BSShader* shader, uint32_t globalTechnique)
	{
		if (globalTechnique != 0x5C000042) {
			return func(shader, globalTechnique);
		}

		auto* shadowState = CS_ENGINE_READ(ShadowState, CapturePoint, globals::game::shadowState);
		auto* graphicsState = CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState);
		auto* renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);

		uint32_t shaderDescriptor = static_cast<uint32_t>(SIE::ShaderCache::GrassShaderTechniques::TruePbr);
		// The early-Z flag vanilla grass SetupTechnique reads (SE 0x14302c8e5 / AE 0x14328cc79). AE's State has 4 more bytes
		// before it, so CommonLib's useEarlyZ (+0x55) is the letterbox flag there. AE 1.7.104's has 12 more than AE (+0x65).
		const bool useEarlyZ = *(reinterpret_cast<const std::uint8_t*>(graphicsState) + Util::VersionedRelocation::Select<std::size_t>(0x55, 0x59, 0x65)) != 0;
		if (useEarlyZ) {
			shaderDescriptor |= static_cast<uint32_t>(SIE::ShaderCache::GrassShaderFlags::AlphaTest);
		}

		if (!Hooks::BSShader_BeginTechnique::thunk(shader, shaderDescriptor, shaderDescriptor, false)) {
			return false;
		}

		// Match vanilla grass depth sampling so the alpha tests cover the same pixels.
		shadowState->SetPSTextureFilterMode(0, RE::BSGraphics::TextureFilterMode::kTrilinear);

		static auto fogMethod = REL::Relocation<void (*)()>(REL::RelocationID(100000, 106707));
		fogMethod();

		if (!CS_ENGINE_READ(Ini, CapturePoint, globals::game::bShadowsOnGrass)->GetBool()) {
			shadowState->SetPSTexture(1, graphicsState->GetRuntimeData().defaultTextureWhite->rendererTexture);
			shadowState->SetPSTextureAddressMode(1, RE::BSGraphics::TextureAddressMode::kClampSClampT);
			shadowState->SetPSTextureFilterMode(1, RE::BSGraphics::TextureFilterMode::kNearest);
		} else {
			shadowState->SetPSTexture(1, renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK]);
			shadowState->SetPSTextureAddressMode(1, RE::BSGraphics::TextureAddressMode::kClampSClampT);
			shadowState->SetPSTextureFilterMode(1, CS_ENGINE_READ(Ini, CapturePoint, globals::game::shadowMaskQuarter)->GetInteger() != 4 ? RE::BSGraphics::TextureFilterMode::kBilinear : RE::BSGraphics::TextureFilterMode::kNearest);
		}
		return true;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSGrassShader_SetupMaterial
{
	static void thunk(RE::BSShader* shader, RE::BSLightingShaderMaterialBase const* material)
	{
		// Let vanilla bind the diffuse texture and clamp addressing, so it matches the depth pass
		func(shader, material);

		const auto technique = static_cast<SIE::ShaderCache::GrassShaderTechniques>(globals::state->currentPixelDescriptor & 0b1111);
		if (technique != SIE::ShaderCache::GrassShaderTechniques::TruePbr) {
			return;
		}

		auto* shadowState = CS_ENGINE_READ(ShadowState, CapturePoint, globals::game::shadowState);
		auto* pbrMaterial = static_cast<const BSLightingShaderMaterialPBR*>(material);
		const auto& grassPSConstants = ShaderConstants::GrassPS::Get();

		RE::BSGraphics::Renderer::PreparePSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);

		TruePBR::SetGrassPBRTextures(pbrMaterial);

		const TruePBR::GrassPBRConstants constants = TruePBR::GetGrassPBRConstants(pbrMaterial);
		shadowState->SetPSConstant(constants.flags, RE::BSGraphics::ConstantGroupLevel::PerMaterial, grassPSConstants.PBRFlags);
		std::array<float, 3> pbrParams1{ constants.params1[0], constants.params1[1], constants.params1[2] };
		shadowState->SetPSConstant(pbrParams1, RE::BSGraphics::ConstantGroupLevel::PerMaterial, grassPSConstants.PBRParams1);
		std::array<float, 4> pbrParams2{ constants.params2[0], constants.params2[1], constants.params2[2], constants.params2[3] };
		std::array<float, 4> pbrParams3{ constants.params3[0], constants.params3[1], constants.params3[2], constants.params3[3] };
		std::array<float, 4> pbrParams4{ constants.params4[0], constants.params4[1], constants.params4[2], constants.params4[3] };
		std::array<float, 4> pbrParams5{ constants.params5[0], constants.params5[1], constants.params5[2], constants.params5[3] };
		shadowState->SetPSConstant(pbrParams2, RE::BSGraphics::ConstantGroupLevel::PerMaterial, grassPSConstants.PBRParams2);
		shadowState->SetPSConstant(pbrParams3, RE::BSGraphics::ConstantGroupLevel::PerMaterial, grassPSConstants.PBRParams3);
		shadowState->SetPSConstant(pbrParams4, RE::BSGraphics::ConstantGroupLevel::PerMaterial, grassPSConstants.PBRParams4);
		shadowState->SetPSConstant(pbrParams5, RE::BSGraphics::ConstantGroupLevel::PerMaterial, grassPSConstants.PBRParams5);

		RE::BSGraphics::Renderer::FlushPSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
		RE::BSGraphics::Renderer::ApplyPSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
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
						} else if (shaderProperty->GetMaterialType() == RE::BSShaderMaterial::Type::kLighting && !IsPBRShaderProperty(shaderProperty)) {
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

struct PBR_BSLightingShader_SetupMaterial
{
	static void thunk(RE::BSLightingShader* shader, RE::BSLightingShaderMaterialBase const* material)
	{
		if (!material)
			return;

		if (globals::features::truePBR.BSLightingShader_SetupMaterial(shader, material)) {
			return;
		}

		// Vanilla dereferences these unconditionally; they are null when the texture set never loaded or was cleared.
		if ((material->diffuseRenderTargetSourceIndex == -1 && !material->diffuseTexture) || !material->normalTexture) {
			return;
		}

		func(shader, material);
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
	stl::write_vfunc<0x2A, BSLightingShaderProperty_GetRenderPasses>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_vfunc<0x2C, BSLightingShaderProperty_GetRenderPasses_LocalMap>(RE::VTABLE_BSLightingShaderProperty[0]);
	NativeHooks::ReplacedBy<BSLightingShaderProperty_GetRenderPasses>("the object records (Integrations/TruePBR)");
	NativeHooks::ReplacedBy<BSLightingShaderProperty_GetRenderPasses_LocalMap>("the local map's draws (Features/MenuViews)");
	stl::detour_thunk<BSLightingShaderProperty_OnLoadTextureSet>(REL::RelocationID(99865, 106510));

	logger::info("[TruePBR] Hooking BSLightingShader");
	stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::detour_thunk_ignore_func<BSLightingShader_GetPixelTechnique>(REL::RelocationID(101633, 108700));
	NativeHooks::ReplacedBy<BSLightingShader_SetupGeometry, BSLightingShader_GetPixelTechnique>("the object records and descriptors (Integrations/TruePBR)");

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

	logger::info("[TruePBR] Hooking BSGrassShaderProperty");
	stl::write_vfunc<0x2A, BSGrassShaderProperty_GetRenderPasses>(RE::VTABLE_BSGrassShaderProperty[0]);

	logger::info("[TruePBR] Hooking BSGrassShader");
	stl::write_vfunc<0x2, BSGrassShader_SetupTechnique>(RE::VTABLE_BSGrassShader[0]);
	stl::write_vfunc<0x4, BSGrassShader_SetupMaterial>(RE::VTABLE_BSGrassShader[0]);
	NativeHooks::ReplacedBy<BSGrassShaderProperty_GetRenderPasses, BSGrassShader_SetupTechnique, BSGrassShader_SetupMaterial>("the grass draws (Features/Grass)");

	logger::info("[TruePBR] Hooking TESObjectSTAT");
	stl::write_vfunc<0x4A, TESBoundObject_Clone3D>(RE::VTABLE_TESObjectSTAT[0]);

	logger::info("[TruePBR] Hooking TESObjectLAND");
	stl::detour_thunk<PBR_TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));

	logger::info("[TruePBR] Hooking BSLightingShader::SetupMaterial");
	stl::write_vfunc<0x4, PBR_BSLightingShader_SetupMaterial>(RE::VTABLE_BSLightingShader[0]);
	NativeHooks::ReplacedBy<PBR_BSLightingShader_SetupMaterial>("the material records (Integrations/TruePBR)");
}

void TruePBR::DataLoaded()
{
	defaultPbrLandTextureSet = RE::TESForm::LookupByEditorID<RE::BGSTextureSet>("DefaultPBRLand");
	SetupDefaultPBRLandTextureSet();
}

void TruePBR::SetupDefaultPBRLandTextureSet()
{
	if (!defaultLandTextureSetReplaced && defaultPbrLandTextureSet != nullptr) {
		if (auto* defaultLandTexture = GetDefaultLandTexture()) {
			logger::info("[TruePBR] replacing default land texture set record with {}", defaultPbrLandTextureSet->GetFormEditorID());
			defaultLandTexture->textureSet = defaultPbrLandTextureSet;
			defaultLandTextureSetReplaced = true;
		}
	}
}

ID3D11ShaderResourceView* TruePBR::GetLandscapeDisplacementSRV(uint32_t layer) const
{
	return layer < BSLightingShaderMaterialPBRLandscape::NumTiles ? extendedRendererState.PSTexture[layer] : nullptr;
}

void TruePBR::SetShaderResources(ID3D11DeviceContext* a_context)
{
	uint32_t mask = extendedRendererState.PSResourceModifiedBits;

	if (mask == 0) [[likely]] {
		// No dirty slots, early exit
		return;
	}

	constexpr uint32_t firstTexture = ExtendedRendererState::FirstPSTexture;
	auto& textures = extendedRendererState.PSTexture;

	while (mask) {
		// Find index of the least significant set bit
		uint32_t batchStart = std::countr_zero(mask);

		// Check for consecutive set bits and batch them
		uint32_t shiftedMask = mask >> batchStart;
		uint32_t batchCount = std::countr_one(shiftedMask);

		// Issue one API call for this batch
		a_context->PSSetShaderResources(
			firstTexture + batchStart,
			batchCount,
			&textures[batchStart]);

		// Clear the bits we just processed
		uint32_t clearMask = ((1u << batchCount) - 1u) << batchStart;
		mask &= ~clearMask;
	}

	// Reset modified bits
	extendedRendererState.PSResourceModifiedBits = 0;
}
