#include "Features/PhysicalSky.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/PhysicalSky/CloudMaps.h"
#include "I18n/I18n.h"
#include "Util.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <imgui_stdlib.h>

#define I18N_KEY_PREFIX "feature.physical_sky."

namespace
{
	constexpr const char* kAssetRoot = "Data/Textures/PhysicalSky/LocalNdf";

	float ClampFinite(float value, float minimum, float maximum, float fallback)
	{
		return std::isfinite(value) ? std::clamp(value, minimum, maximum) : fallback;
	}

	CloudMap2D CreateLocalTexture(uint32_t dimension, uint32_t count, const char* name)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = dimension;
		desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.ArraySize = count;
		desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		return CloudMaps::MakeTexture2D(desc, name, true);
	}
}

std::filesystem::path LocalNdfManager::AssetPath(const std::string& asset)
{
	if (asset.empty() || !std::ranges::all_of(asset, [](unsigned char c) {
			return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
		}))
		return {};
	return std::filesystem::path(kAssetRoot) / asset;
}

void LocalNdfManager::RefreshAssets()
{
	assetScan.Start(PhysicalSkyFiles(), [] {
		std::vector<std::string> found;
		std::error_code error;
		for (std::filesystem::directory_iterator it(kAssetRoot, error), end; !error && it != end; it.increment(error)) {
			if (it->is_directory(error)) {
				const auto id = Util::PathHelpers::ToUtf8(it->path().filename());
				if (!AssetPath(id).empty())
					found.push_back(id);
			}
		}
		std::ranges::sort(found);
		return found;
	});
	scanned = true;
	key.clear();
}

void LocalNdfManager::SetupResources()
{
	height = CreateLocalTexture(1, 1, "PhysicalSky::LocalNdfHeight");
	modeling = CreateLocalTexture(1, 1, "PhysicalSky::LocalNdfModeling");
	maximum = CreateLocalTexture(1, 1, "PhysicalSky::LocalNdfMaximum");
	++mapSet;
	placement = {};
	activeAssets.clear();
}

NdfTextureSet LocalNdfManager::GetTextures() const
{
	return { height, modeling };
}

bool LocalNdfManager::Update(const NdfSettings& settings, TextureManager& textures, const std::string& worldspace)
{
	struct Layer
	{
		Parameters data;
		std::array<CloudTexture, 3> sources;
		float weight;
		std::string asset;
	};
	std::vector<Layer> layers;
	rejectedAssets.clear();
	float2 minimum = { FLT_MAX, FLT_MAX }, maximumPosition = { -FLT_MAX, -FLT_MAX };
	float minAltitude = FLT_MAX, maxAltitude = -FLT_MAX;
	for (const auto& endpoint : settings.localCloud.states) {
		LocalNdfState instance;
		try {
			instance = endpoint.at("value").get<LocalNdfState>();
		} catch (const nlohmann::json::exception&) {
			rejectedAssets.push_back(T(TKEY("local_ndf_invalid_state"), "Invalid cloud state"));
			continue;
		}
		const float endpointWeight = endpoint.at("weight").get<float>();
		if (endpointWeight <= 0.f)
			continue;
		if (!instance.enabled || instance.worldspace.empty() || instance.worldspace != worldspace)
			continue;
		const float strength = ClampFinite(instance.strength, 0.f, 1.f, 1.f);
		const float modelWeight = strength * ClampFinite(instance.modelingWeight, 0.f, 1.f, 1.f);
		const float heightWeight = strength * ClampFinite(instance.heightWeight, 0.f, 1.f, 1.f);
		if (modelWeight == 0.f && heightWeight == 0.f)
			continue;
		const auto path = AssetPath(instance.asset);
		if (path.empty()) {
			rejectedAssets.push_back(instance.asset);
			continue;
		}
		const auto heightPath = (path / "Height.dds").string();
		const auto modelingPath = (path / "Modeling.dds").string();
		const auto maskPath = (path / "Mask.dds").string();
		if (heightWeight > 0.f)
			textures.EnsureLoaded(heightPath);
		textures.EnsureLoaded(modelingPath);
		textures.EnsureLoaded(maskPath, true);
		// The cloud joins once its textures are read.
		if ((heightWeight > 0.f && textures.Waiting(heightPath)) || textures.Waiting(modelingPath) || textures.Waiting(maskPath))
			continue;
		const bool hasMask = !textures.Absent(maskPath);
		NdfTextureSet maps{ heightWeight > 0.f ? textures.Query(heightPath) : nullptr, textures.Query(modelingPath) };
		const auto mask = hasMask ? textures.Query(maskPath) : nullptr;
		if (!NdfManager::IsTextureNdf(maps.modeling.file, 3) || (heightWeight > 0.f && !NdfManager::IsTexturePair(maps)) || (hasMask && !NdfManager::IsTextureNdf(mask, 1))) {
			rejectedAssets.push_back(instance.asset);
			continue;
		}
		Parameters data{};
		data.centerSize = float4{ ClampFinite(instance.center.x, -1e7f, 1e7f, 0.f), ClampFinite(instance.center.y, -1e7f, 1e7f, 0.f),
			ClampFinite(instance.size.x, 1.f, 128000.f, 16384.f), ClampFinite(instance.size.y, 1.f, 128000.f, 16384.f) };
		const float angle = ClampFinite(instance.rotation, -36000.f, 36000.f, 0.f) * 0.01745329252f;
		data.rotationWeights = float4{ std::cos(angle), std::sin(angle), modelWeight, heightWeight };
		data.heightFeather = float4{ ClampFinite(instance.altitude, -24000.f, 48000.f, 256.f), ClampFinite(instance.heightSpan, 1.f, 24000.f, 1792.f),
			ClampFinite(instance.feather, 0.f, std::min(data.centerSize.z, data.centerSize.w) * 0.5f, 200.f), 0.f };
		data.hasMask = hasMask ? 1u : 0u;
		data.modelingAlpha = instance.modelingAlpha ? 1u : 0u;
		data.modelingBlend = instance.modelingBlend == LocalNdfBlendMode::Maximum ? 1u : 0u;
		const float2 radius = { (std::abs(data.rotationWeights.x) * data.centerSize.z + std::abs(data.rotationWeights.y) * data.centerSize.w) * 0.5f,
			(std::abs(data.rotationWeights.y) * data.centerSize.z + std::abs(data.rotationWeights.x) * data.centerSize.w) * 0.5f };
		minimum.x = std::min(minimum.x, data.centerSize.x - radius.x);
		minimum.y = std::min(minimum.y, data.centerSize.y - radius.y);
		maximumPosition.x = std::max(maximumPosition.x, data.centerSize.x + radius.x);
		maximumPosition.y = std::max(maximumPosition.y, data.centerSize.y + radius.y);
		if (heightWeight > 0.f) {
			minAltitude = std::min(minAltitude, data.heightFeather.x);
			maxAltitude = std::max(maxAltitude, data.heightFeather.x + data.heightFeather.y);
		}
		layers.push_back({ data, { maps.height, maps.modeling, mask }, endpointWeight, instance.asset });
	}
	std::sort(layers.begin(), layers.end(), [](const Layer& a, const Layer& b) {
		if (a.asset != b.asset)
			return a.asset < b.asset;
		return std::memcmp(&a.data, &b.data, sizeof(Parameters)) < 0;
	});
	std::vector<float4> nextWeights;
	for (const auto& layer : layers)
		nextWeights.push_back({ layer.weight, static_cast<float>(layer.data.modelingBlend), 0.f, 0.f });
	if (nextWeights.empty())
		nextWeights.push_back({});
	placement.layerWeights = std::move(nextWeights);
	std::string nextKey = worldspace;
	nextKey.push_back('\0');
	for (const auto& layer : layers) {
		nextKey.append(reinterpret_cast<const char*>(&layer.data), sizeof(layer.data));
		nextKey.append(layer.asset).push_back('\0');
	}
	const float requestedTexelSize = ClampFinite(settings.localTexelSize, 1.f, 512.f, 32.f);
	nextKey.append(reinterpret_cast<const char*>(&requestedTexelSize), sizeof(requestedTexelSize));
	if (key == nextKey && textureRevision == textures.revision)
		return false;
	activeAssets.clear();
	placement.rect = placement.altitude = float4{};
	uint32_t dimension = 1;
	effectiveTexelSize = 0.f;
	if (!layers.empty()) {
		const float extent = std::max(maximumPosition.x - minimum.x, maximumPosition.y - minimum.y);
		effectiveTexelSize = std::max(requestedTexelSize, extent / 2044.f);
		minimum.x = std::floor(minimum.x / effectiveTexelSize) * effectiveTexelSize - effectiveTexelSize;
		minimum.y = std::floor(minimum.y / effectiveTexelSize) * effectiveTexelSize - effectiveTexelSize;
		dimension = std::clamp(static_cast<uint32_t>(std::ceil(std::max(maximumPosition.x - minimum.x, maximumPosition.y - minimum.y) / effectiveTexelSize)) + 1u, 1u, 2048u);
		const float side = dimension * effectiveTexelSize;
		placement.rect = float4{ minimum.x, minimum.y, 1.f / side, 1.f / side };
		placement.altitude = float4{ minAltitude <= maxAltitude ? minAltitude : 0.f, minAltitude <= maxAltitude ? maxAltitude - minAltitude : 0.f, 1.f, static_cast<float>(layers.size()) };
	}
	const auto count = static_cast<uint32_t>(std::max<size_t>(layers.size(), 1));
	std::vector<std::array<CloudTexture, 3>> sources;
	for (const auto& layer : layers)
		sources.push_back(layer.sources);
	// Other sources need another registration. The clouds draw the last placement from the last maps until then, so those stay as they are.
	if (!height || height->Desc().Width != dimension || mapSources != sources) {
		mapSources = std::move(sources);
		height = CreateLocalTexture(dimension, count, "PhysicalSky::LocalNdfHeight");
		modeling = CreateLocalTexture(dimension, count, "PhysicalSky::LocalNdfModeling");
		maximum = CreateLocalTexture(dimension, count, "PhysicalSky::LocalNdfMaximum");
		++mapSet;
	}
	using Input = CloudMaps::Input;
	std::vector<CloudMaps::Step> steps;
	// Each layer writes its own slice, and the shader clears every texel it covers.
	const auto add = [&](std::string a_name, const Parameters& a_data, const std::array<CloudTexture, 3>& a_sources, uint32_t a_slice) {
		CloudMaps::Step step{ .name = std::move(a_name),
			.program = CloudMaps::Program::LocalNdf,
			.inputs = { Input::Srv(a_sources[0]), Input::Srv(a_sources[1]), Input::Srv(a_sources[2]), Input::UavArray(height),
				Input::UavArray(modeling), Input::UavArray(maximum), Input::SamplerOf(CloudMaps::Sampler::ClampLinear),
				Input::Latch(), Input::Word(a_slice) },
			.groups = { (dimension + 7u) / 8u, (dimension + 7u) / 8u, 1 } };
		step.Constants(a_data);
		steps.push_back(std::move(step));
	};
	for (size_t index = 0; index < layers.size(); ++index) {
		auto& layer = layers[index];
		layer.data.rect = placement.rect;
		layer.data.altitude = placement.altitude;
		layer.data.dimension = dimension;
		add(std::format("local.{}", index), layer.data, layer.sources, static_cast<uint32_t>(index));
		activeAssets.push_back(layer.asset);
	}
	// No layer: zero weights write zeros.
	if (layers.empty())
		add("local.empty", Parameters{ .dimension = dimension }, {}, 0);
	CloudMaps::Get().Submit(CloudMaps::Owner::Local, std::move(steps));
	textureRevision = textures.revision;
	key = std::move(nextKey);
	return true;
}

void LocalNdfManager::DrawSettings(NdfSettings& settings, const std::string& worldspace, float2 cameraMeters)
{
	if (!scanned)
		RefreshAssets();
	if (auto found = assetScan.Take())
		assets = std::move(*found);
	if (ImGui::Button(T(TKEY("local_ndf_scan"), "Scan asset folders")))
		RefreshAssets();
	ImGui::TextUnformatted(kAssetRoot);
	ImGui::TextWrapped("%s", T(TKEY("local_ndf_scene_hint"), "Each scene stores one complete local cloud. Weather and time transitions crossfade the endpoint cloud maps; an empty state fades back to global clouds."));
	const auto* armed = SceneWidgetInterceptor::GetArmedContext();
	const bool scene = armed && !armed->baseline;
	auto* manager = SceneSettingsManager::GetSingleton();
	const SceneSettingsManager::SettingIdentity identity{ "PhysicalSky", { "cloudMap" }, "localCloud" };
	std::optional<size_t> entryIndex;
	nlohmann::json value = settings.localCloud;
	bool editable = true;
	if (scene) {
		entryIndex = manager->FindContextUserEntry(armed->contextId, identity.featureShortName, identity.settingPath, identity.settingKey);
		const auto entries = manager->GetContextEntries(armed->contextId);
		const bool active = entryIndex && *entryIndex < entries.size() && !entries[*entryIndex].deleted;
		if (active) {
			value = entries[*entryIndex].value;
			editable = !entries[*entryIndex].paused;
		} else {
			if (ImGui::Button(T(TKEY("local_ndf_scene_override"), "Override local cloud in this scene"))) {
				if (entryIndex)
					manager->ClearContextTombstone(armed->contextId, identity.featureShortName, identity.settingPath, identity.settingKey);
				manager->AddContextSetting(armed->contextId, identity.featureShortName, identity.settingPath, identity.settingKey);
			}
			return;
		}
		if (active && ImGui::Button(T(TKEY("local_ndf_scene_inherit"), "Remove override / inherit"))) {
			manager->RemoveContextSetting(armed->contextId, *entryIndex);
			return;
		}
	} else {
		ImGui::DragFloat(T(TKEY("local_ndf_texel"), "Requested texel size (m)"), &settings.localTexelSize, 1.f, 1.f, 512.f);
		Util::HoverTip(T(TKEY("local_ndf_texel_tooltip"), "World size of one texel in the cached local-cloud atlas. Smaller values keep more detail; large clouds may still be coarser because the atlas is capped at 2048 texels."));
	}
	LocalNdfState state;
	state.enabled = false;
	state.worldspace = worldspace;
	state.center = cameraMeters;
	if (!assets.empty())
		state.asset = assets.front();
	if (SceneBlend::IsValid(value) && !value["states"].empty()) {
		const auto endpoint = std::max_element(value["states"].begin(), value["states"].end(), [](const auto& lhs, const auto& rhs) {
			return lhs["weight"].template get<float>() < rhs["weight"].template get<float>();
		});
		try {
			state = (*endpoint)["value"].get<LocalNdfState>();
		} catch (const nlohmann::json::exception&) {
		}
		if (value["states"].size() > 1)
			ImGui::TextWrapped("%s", T(TKEY("local_ndf_edit_mixed"), "A transition is active. Editing captures the strongest endpoint as a single cloud state."));
	}
	ImGui::BeginDisabled(!editable);
	bool changed = false;
	changed |= ImGui::Checkbox(T(TKEY("local_ndf_enabled"), "Enable local cloud"), &state.enabled);
	changed |= ImGui::InputText(T(TKEY("local_ndf_asset"), "Asset folder ID"), &state.asset);
	if (ImGui::BeginCombo(T(TKEY("local_ndf_assets"), "Available assets"), state.asset.c_str())) {
		for (const auto& asset : assets)
			if (ImGui::Selectable(asset.c_str(), asset == state.asset)) {
				state.asset = asset;
				changed = true;
			}
		ImGui::EndCombo();
	}
	changed |= ImGui::InputText(T(TKEY("local_ndf_worldspace"), "Worldspace Editor ID"), &state.worldspace);
	if (state.worldspace.empty() || state.worldspace != worldspace)
		ImGui::TextWrapped("%s", T(TKEY("local_ndf_other_world"), "Inactive here: assign the current worldspace to preview this state."));
	if (ImGui::Button(T(TKEY("local_ndf_camera"), "Move to camera / current worldspace"))) {
		state.center = cameraMeters;
		state.worldspace = worldspace;
		changed = true;
	}
	if (ImGui::Button(T(TKEY("local_ndf_stationary_maximum"), "Stationary maximum overlay preset"))) {
		state.center = float2{};
		state.size = float2{ 16384.f, 16384.f };
		state.rotation = 0.f;
		state.strength = state.modelingWeight = 1.f;
		state.heightWeight = state.feather = 0.f;
		state.modelingAlpha = true;
		state.modelingBlend = LocalNdfBlendMode::Maximum;
		changed = true;
	}
	ImGui::TextWrapped("%s", T(TKEY("local_ndf_stationary_maximum_hint"), "Preset: world origin, 16384 m square, RGB maximum at full strength, no height influence or edge feather. Global cloud settings are unchanged."));
	changed |= ImGui::DragFloat2(T(TKEY("local_ndf_center"), "World X / Y (m)"), &state.center.x, 10.f);
	Util::HoverTip(T(TKEY("local_ndf_center_tooltip"), "World position of the map's center in metres. The cloud stays anchored there while the weather moves."));
	changed |= ImGui::DragFloat2(T(TKEY("local_ndf_size"), "Width / length (m)"), &state.size.x, 10.f, 1.f, 128000.f);
	changed |= ImGui::DragFloat(T(TKEY("local_ndf_rotation"), "Rotation (degrees)"), &state.rotation, 1.f);
	Util::HoverTip(T(TKEY("local_ndf_rotation_tooltip"), "Turns the rectangle around its center. Positive values turn local +X toward world +Y."));
	ImGui::BeginDisabled(state.heightWeight <= 0.f);
	changed |= ImGui::DragFloat(T(TKEY("local_ndf_altitude"), "Height zero (m)"), &state.altitude, 10.f, -24000.f, 48000.f);
	Util::HoverTip(T(TKEY("local_ndf_altitude_tooltip"), "Altitude of the map's height 0 above the worldspace ground level. Only used when Height influence is above zero."));
	changed |= ImGui::DragFloat(T(TKEY("local_ndf_height_span"), "Height span (m)"), &state.heightSpan, 10.f, 1.f, 24000.f);
	Util::HoverTip(T(TKEY("local_ndf_height_span_tooltip"), "Vertical distance covered by the map's heights from 0 to 1. Only used when Height influence is above zero."));
	ImGui::EndDisabled();
	changed |= ImGui::SliderFloat(T(TKEY("local_ndf_strength"), "Local cloud strength"), &state.strength, 0.f, 1.f);
	Util::HoverTip(T(TKEY("local_ndf_strength_tooltip"), "Overall strength of the local cloud, multiplying both the modeling and height influence."));
	const char* blendNames[] = { T(TKEY("local_ndf_interpolate"), "Interpolate"), T(TKEY("local_ndf_maximum"), "Maximum") };
	int blend = state.modelingBlend == LocalNdfBlendMode::Maximum ? 1 : 0;
	if (ImGui::Combo(T(TKEY("local_ndf_blend"), "Modeling blend"), &blend, blendNames, 2)) {
		state.modelingBlend = static_cast<LocalNdfBlendMode>(blend);
		changed = true;
	}
	Util::HoverTip(T(TKEY("local_ndf_blend_tooltip"), "Interpolate fades the weather toward the map, so the map can also clear clouds. Maximum keeps the larger of each coverage and type value and never clears clouds."));
	changed |= ImGui::SliderFloat(T(TKEY("local_ndf_model_weight"), "Modeling influence"), &state.modelingWeight, 0.f, 1.f);
	Util::HoverTip(T(TKEY("local_ndf_model_weight_tooltip"), "How strongly the map's coverage and cloud types replace the weather's."));
	changed |= ImGui::SliderFloat(T(TKEY("local_ndf_height_weight"), "Height influence"), &state.heightWeight, 0.f, 1.f);
	Util::HoverTip(T(TKEY("local_ndf_height_weight_tooltip"), "How strongly the map's cloud bottom and top replace the weather's. At 0 the weather's heights are kept and Height.dds is not needed."));
	if (state.heightWeight <= 0.f)
		ImGui::TextWrapped("%s", T(TKEY("local_ndf_no_height"), "Height influence is zero: Height.dds is not required and does not affect cloud bounds."));
	changed |= ImGui::DragFloat(T(TKEY("local_ndf_feather"), "Edge feather (m)"), &state.feather, 1.f, 0.f, 64000.f);
	Util::HoverTip(T(TKEY("local_ndf_feather_tooltip"), "Width of the fade at the rectangle's edges, so the map blends into the surrounding weather instead of ending abruptly."));
	changed |= ImGui::Checkbox(T(TKEY("local_ndf_alpha"), "Use modeling alpha as mask"), &state.modelingAlpha);
	Util::HoverTip(T(TKEY("local_ndf_alpha_tooltip"), "Uses Modeling.dds alpha as the influence mask. Disable it if the alpha channel holds unrelated data."));
	if (state.modelingBlend == LocalNdfBlendMode::Interpolate)
		ImGui::TextWrapped("%s", T(TKEY("local_ndf_interpolate_hint"), "Alpha zero preserves the background weather, including its height when height influence is enabled. Disable alpha to replace the field at full influence; zero source coverage then clears background clouds."));
	if (state.modelingBlend == LocalNdfBlendMode::Maximum)
		ImGui::TextWrapped("%s", T(TKEY("local_ndf_maximum_hint"), "Maximum combines coverage and profile types independently, so they may come from different maps. It never clears background clouds and ignores modeling alpha for RGB. Height blending still uses alpha when enabled."));
	ImGui::EndDisabled();
	if (changed && editable) {
		globals::features::physicalSky.volMainHistoryValid = false;
		SceneBlend selection;
		selection.states.push_back({ { "value", state }, { "weight", 1.f } });
		if (scene && entryIndex) {
			const SceneSettingsManager::EntryValueUpdate update{ *entryIndex, selection };
			manager->UpdateContextEntryValues(armed->contextId, { &update, 1 }, true);
		} else {
			settings.localCloud = selection;
			manager->RecordBaselineEdit(identity, selection);
		}
	}
	for (const auto& asset : rejectedAssets)
		ImGui::TextWrapped("%s: %s", T(TKEY("local_ndf_rejected"), "Rejected local cloud asset"), asset.c_str());
}

void LocalNdfManager::DrawDebug()
{
	if (!ImGui::TreeNode(T(TKEY("local_ndf_debug"), "Local NDF resources")))
		return;
	ImGui::Text("%s: %zu", T(TKEY("local_ndf_active"), "Active transition endpoints"), activeAssets.size());
	ImGui::Text("%s: %.2f", T(TKEY("local_ndf_effective_texel"), "Effective texel size (m; atlas limited to 2048)"), effectiveTexelSize);
	ImGui::Text("XY: %.2f, %.2f; Z: %.2f .. %.2f", placement.rect.x, placement.rect.y, placement.altitude.x, placement.altitude.x + placement.altitude.y);
	for (size_t i = 0; i < activeAssets.size(); ++i)
		ImGui::Text("%s: %.4f", activeAssets[i].c_str(), placement.layerWeights[i].x);
	ImGui::TreePop();
}

#undef I18N_KEY_PREFIX
