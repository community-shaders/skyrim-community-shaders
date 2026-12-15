#include "Features/PhysicalSky.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/PhysicalSky/ORGCloudMaps.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Util.h"

#include <DDSTextureLoader.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <imgui_stdlib.h>
#include <numbers>

#define I18N_KEY_PREFIX "feature.physical_sky."

std::string NdfTextureManager::Key(const std::filesystem::path& path)
{
	if (path.empty())
		return {};
	const auto utf8 = path.lexically_normal().generic_u8string();
	std::string result(utf8.begin(), utf8.end());
	std::ranges::transform(result, result.begin(), [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c); });
	return result;
}

void NdfTextureManager::EnsureLoaded(const std::string& path)
{
	if (!path.empty() && !loadResults.contains(Key(std::filesystem::u8path(path))))
		LoadTexture(std::filesystem::u8path(path));
}

void NdfTextureManager::Reload()
{
	std::vector<std::string> paths;
	for (const auto& [path, result] : loadResults)
		paths.push_back(path);
	for (const auto& path : paths)
		LoadTexture(std::filesystem::u8path(path));
}

bool NdfTextureManager::LoadTexture(std::filesystem::path path)
{
	if (path.empty())
		return false;
	const auto key = Key(path);
	winrt::com_ptr<ID3D11ShaderResourceView> loaded;
	const HRESULT result = DirectX::CreateDDSTextureFromFile(globals::d3d::device, globals::d3d::context,
		path.wstring().c_str(), nullptr, loaded.put());
	loadResults[key] = result;
	if (FAILED(result)) {
		texList.erase(key);
		logger::warn("Cloud texture load failed: {} (0x{:08X})", key, static_cast<uint32_t>(result));
	} else {
		texList[key] = std::move(loaded);
	}
	++revision;
	return SUCCEEDED(result);
}

void NdfTextureManager::DrawUI()
{
	ImGui::InputText(T(TKEY("path"), "Path"), &uiPath, 0);
	if (Util::Button(T(TKEY("load"), "Load"))) {
		LoadTexture(std::filesystem::u8path(uiPath));
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("remove"), "Remove"))) {
		loadResults[Key(std::filesystem::u8path(uiPath))] = S_FALSE;
		if (texList.erase(Key(std::filesystem::u8path(uiPath))))
			++revision;
	}

	if (ImGui::BeginListBox(T(TKEY("loaded_textures"), "Loaded Textures"))) {
		for (const auto& path : ListPaths()) {
			if (ImGui::Selectable(path.c_str(), uiPath == path))
				uiPath = path;
		}
		ImGui::EndListBox();
	}
	for (const auto& [path, result] : loadResults) {
		if (FAILED(result)) {
			ImGui::TextColored({ 1, 0.6f, 0.2f, 1 }, "%s: %s (0x%08X)",
				T(TKEY("texture_load_failed"), "Texture load failed; reload after correcting the file"), path.c_str(), static_cast<unsigned>(result));
		}
	}
}

namespace nlohmann
{
	void to_json(json& j, const NdfTextureManager& v)
	{
		std::vector<std::string> tex_list;
		std::ranges::transform(v.texList, std::back_inserter(tex_list), [](auto kvpair) { return kvpair.first; });
		j = tex_list;
	}

	void from_json(const json& j, NdfTextureManager& v)
	{
		if (j.empty())
			return;
		std::vector<std::string> tex_list = j;
		for (auto& tex : tex_list)
			if (!v.LoadTexture(std::filesystem::u8path(tex)))
				logger::warn("Loading texture manager from config: Texture {} missing.", tex);
	}
}

namespace
{
	eastl::unique_ptr<Texture2D> CreateNdfTexture(uint32_t dimension, DXGI_FORMAT format, const char* name, bool mips = false, uint32_t height = 0)
	{
		D3D11_TEXTURE2D_DESC desc{
			.Width = dimension,
			.Height = height ? height : dimension,
			.MipLevels = mips ? 0u : 1u,
			.ArraySize = 1,
			.Format = format,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | (mips ? D3D11_BIND_RENDER_TARGET : 0u),
			.MiscFlags = mips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u
		};
		// A graph twin in the graph modes, where the graph generates it.
		auto texture = ORGCloudMaps::MakeTexture2D(desc, name);
		texture->CreateSRV({ .Format = format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = mips ? UINT(-1) : 1u } });
		texture->CreateUAV({ .Format = format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } });
		return texture;
	}

	float FiniteClamp(float value, float minimum, float maximum, float fallback)
	{
		return std::isfinite(value) ? std::clamp(value, minimum, maximum) : fallback;
	}

	void SanitizeRange(float4& range, bool limitOutput = true)
	{
		range.x = FiniteClamp(range.x, -16.f, 16.f, -1.f);
		range.y = FiniteClamp(range.y, -16.f, 16.f, 1.f);
		if (std::abs(range.y - range.x) < 1e-5f)
			range.y = range.x + 1e-5f;
		range.z = limitOutput ? FiniteClamp(range.z, -16.f, 16.f, 0.f) : (std::isfinite(range.z) ? range.z : 0.f);
		range.w = limitOutput ? FiniteClamp(range.w, -16.f, 16.f, 1.f) : (std::isfinite(range.w) ? range.w : 1.f);
	}
}

void NdfManager::SetupResources()
{
	generatorCb = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<NdfGenerationParameters>());
	noiseCb = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<NdfNoiseParameters>());
	texHeight = CreateNdfTexture(kNdfDim, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::NdfHeight");
	texModeling = CreateNdfTexture(kNdfDim, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::NdfModeling");
	for (auto& texture : noiseTextures)
		texture = CreateNdfTexture(kNdfDim, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::NdfNoise", true);
	D3D11_SAMPLER_DESC desc{
		.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
		.AddressU = D3D11_TEXTURE_ADDRESS_WRAP,
		.AddressV = D3D11_TEXTURE_ADDRESS_WRAP,
		.AddressW = D3D11_TEXTURE_ADDRESS_WRAP,
		.ComparisonFunc = D3D11_COMPARISON_NEVER,
		.MinLOD = 0.f,
		.MaxLOD = D3D11_FLOAT32_MAX
	};
	sampler = nullptr;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&desc, sampler.put()));
}

void NdfManager::CompileShaders(Util::AsyncShaderSet& a_shaders)
{
	generatedValid = false;
	noiseValid.fill(false);
	noiseInputs.fill(nullptr);
	for (auto& resource : noiseInputResources)
		resource = nullptr;
	a_shaders.Add(generatorProgram, L"Data\\Shaders\\PhysicalSky\\NdfGenerate.cs.hlsl");
	a_shaders.Add(noiseProgram, L"Data\\Shaders\\PhysicalSky\\NdfNoise.cs.hlsl");
}

const char* NdfManager::GetSettingsTypeName(const NdfSettings& settings)
{
	return settings.type == NdfType::Texture ?
	           T(TKEY("ndf_type_texture_pair"), "Texture Pair") :
	           T(TKEY("ndf_type_procedural"), "Procedural");
}

const char* NdfManager::GetSettingsHint(const NdfSettings& settings)
{
	return settings.type == NdfType::Texture ?
	           T(TKEY("ndf_hint_texture"),
				   "Two linear 2D textures: height RG = bottom/top, modeling RGB = coverage/top type/bottom type. Heights use the NDF base altitude and height span in Low Clouds.") :
	           T(TKEY("ndf_hint_procedural"),
				   "Two coverage signals and a shared type signal drive the profiles. Height variation changes only the bottom bound. Noise slots can be generated locally or supplied as DDS textures.");
}

namespace
{
	/// Tooltips shared by the weather-noise layer controls of the low-cloud map, middle clouds and cirrus.
	namespace NdfLayerTips
	{
		void NoiseSlot()
		{
			Util::HoverTip(T(TKEY("ndf_noise_slot_tooltip"), "Which of the four shared weather noise inputs drives this layer. Zero feeds the lowest value everywhere."));
		}
		void Frequency()
		{
			Util::HoverTip(T(TKEY("ndf_frequency_tooltip"), "How many times the noise repeats across one weather-map tile. Higher values give smaller features; whole numbers tile without seams."));
		}
		void Offset()
		{
			Util::HoverTip(T(TKEY("ndf_offset_tooltip"), "Shifts the noise across the weather map, in tile widths, to move its features without changing them."));
		}
		void Exponent()
		{
			Util::HoverTip(T(TKEY("ndf_exponent_tooltip"), "Power applied after the remap. Above 1 thins out low values for sparser, more broken features; below 1 fills them in."));
		}
		void ExponentBeforeRemap()
		{
			Util::HoverTip(T(TKEY("ndf_exponent_before_remap_tooltip"), "Power applied before the remap; negative values become 0. Above 1 thins out low values; below 1 fills them in."));
		}
		void InputInterval()
		{
			Util::HoverTip(T(TKEY("ndf_input_interval_tooltip"), "Part of the signed noise range (-1 to 1) stretched onto the output interval. Values outside are clamped, so a narrower interval gives harder edges."));
		}
		void InputIntervalAfterPower()
		{
			Util::HoverTip(T(TKEY("ndf_input_interval_after_power_tooltip"), "Part of the 0 to 1 range left after the power, stretched onto the output interval. Values outside are clamped, so a narrower interval gives harder edges."));
		}
		void OutputInterval()
		{
			Util::HoverTip(T(TKEY("ndf_output_interval_tooltip"), "Range of values this layer produces. Equal values make the layer a constant that ignores the noise."));
		}
	}
}

/// Where a layer applies its exponent, matching NdfGenerate.cs.hlsl.
enum class NdfPower
{
	None,
	AfterRemap,
	BeforeRemap
};

static void DrawNdfLayer(const char* label, NdfNoiseLayer& layer, NdfPower power, const NdfNoiseLayer* defaults = nullptr)
{
	if (!ImGui::TreeNode(label))
		return;
	if (defaults && !SceneWidgetInterceptor::IsArmed() && Util::Button(T(TKEY("ndf_reset_response"), "Restore default response"))) {
		layer.range = defaults->range;
		layer.exponent = defaults->exponent;
	}
	if (!SceneWidgetInterceptor::IsArmed()) {
		const char* slotNames[] = { "0", "1", "2", "3", T(TKEY("ndf_noise_slot_zero"), "Zero") };
		int slot = static_cast<int>(std::min(layer.noise, 4u));
		if (ImGui::Combo(T(TKEY("ndf_noise_slot"), "Noise slot"), &slot, slotNames, IM_ARRAYSIZE(slotNames)))
			layer.noise = static_cast<uint32_t>(slot);
		NdfLayerTips::NoiseSlot();
	}
	ImGui::DragFloat(T(TKEY("ndf_frequency"), "Frequency"), &layer.frequency, 0.05f, 0.f, 64.f);
	NdfLayerTips::Frequency();
	ImGui::DragFloat2(T(TKEY("ndf_offset"), "Offset"), &layer.offset.x, 0.005f);
	NdfLayerTips::Offset();
	if (power != NdfPower::None) {
		ImGui::SliderFloat(T(TKEY("ndf_exponent"), "Exponent"), &layer.exponent, 0.01f, 8.f);
		if (power == NdfPower::BeforeRemap)
			NdfLayerTips::ExponentBeforeRemap();
		else
			NdfLayerTips::Exponent();
	}
	ImGui::TextUnformatted(T(TKEY("ndf_remap"), "Remap"));
	ImGui::DragFloat2(T(TKEY("ndf_input_interval"), "Input interval"), &layer.range.x, 0.01f, -16.f, 16.f);
	if (power == NdfPower::BeforeRemap)
		NdfLayerTips::InputIntervalAfterPower();
	else
		NdfLayerTips::InputInterval();
	ImGui::DragFloat2(T(TKEY("ndf_output_interval"), "Output interval"), &layer.range.z, 0.01f, -16.f, 16.f);
	NdfLayerTips::OutputInterval();
	ImGui::TreePop();
}

static void DrawNdfParameters(NdfGenerationParameters& parameters)
{
	DrawNdfLayer(T(TKEY("ndf_primary_coverage"), "Primary coverage"), parameters.primary, NdfPower::AfterRemap);
	DrawNdfLayer(T(TKEY("ndf_secondary_coverage"), "Secondary coverage"), parameters.secondary, NdfPower::AfterRemap);
	DrawNdfLayer(T(TKEY("ndf_coverage_gain"), "Coverage gain"), parameters.coverageGain, NdfPower::None);
	const auto defaultType = NdfGenerationParameters{}.modeling;
	DrawNdfLayer(T(TKEY("ndf_top_type_noise"), "Top type / shared type noise"), parameters.modeling, NdfPower::AfterRemap, &defaultType);
	if (ImGui::TreeNode(T(TKEY("ndf_bottom_type"), "Bottom type"))) {
		ImGui::DragFloat2(T(TKEY("ndf_input_interval"), "Input interval"), &parameters.bottomTypeRange.x, 0.01f, -16.f, 16.f);
		NdfLayerTips::InputInterval();
		ImGui::DragFloat2(T(TKEY("ndf_output_interval"), "Output interval"), &parameters.bottomTypeRange.z, 0.01f, -16.f, 16.f);
		NdfLayerTips::OutputInterval();
		ImGui::SliderFloat(T(TKEY("ndf_exponent"), "Exponent"), &parameters.bottomTypeExponent, 0.01f, 8.f);
		NdfLayerTips::Exponent();
		ImGui::TreePop();
	}
	DrawNdfLayer(T(TKEY("ndf_type_gain"), "Type gain"), parameters.modelingGain, NdfPower::None);
	ImGui::PushID("heightAuxiliaryRange");
	ImGui::TextUnformatted(T(TKEY("ndf_height_auxiliary"), "Bottom shaping start from top type"));
	const auto shapingStartTip = [] {
		Util::HoverTip(T(TKEY("ndf_height_auxiliary_tooltip"), "Remaps top type to the fraction of cloud height where the soft base begins, so each cloud type can start its density ramp at a different height. An output of [0, 0] leaves the base unchanged."));
	};
	ImGui::DragFloat2(T(TKEY("ndf_input_interval"), "Input interval"), &parameters.heightAuxiliaryRange.x, 0.01f, -16.f, 16.f);
	shapingStartTip();
	ImGui::DragFloat2(T(TKEY("ndf_output_interval"), "Output interval"), &parameters.heightAuxiliaryRange.z, 0.01f, -16.f, 16.f);
	shapingStartTip();
	ImGui::PopID();
	ImGui::SliderFloat2(T(TKEY("ndf_base_height_rg"), "Base height RG"), &parameters.baseHeight.x, 0.f, 1.f);
	Util::HoverTip(T(TKEY("ndf_base_height_rg_tooltip"), "Normalized cloud bottom and top before height variation, as fractions of NDF Height Span above NDF Base Altitude."));
	if (!SceneWidgetInterceptor::IsArmed()) {
		bool fromCoverage = parameters.heightFromCoverage != 0u;
		if (ImGui::Checkbox(T(TKEY("ndf_height_from_coverage"), "Height variation from coverage"), &fromCoverage))
			parameters.heightFromCoverage = fromCoverage ? 1u : 0u;
		Util::HoverTip(T(TKEY("ndf_height_from_coverage_tooltip"), "Drives bottom height variation from the final coverage instead of its own noise, so base height follows cloud density rather than an independent pattern."));
	}
	DrawNdfLayer(T(TKEY("ndf_bottom_height_variation"), "Bottom height variation"), parameters.heightVariation, NdfPower::BeforeRemap);
	ImGui::DragFloat2(T(TKEY("ndf_weather_offset"), "Weather offset (m)"), &parameters.windOffset.x, 1.f);
	Util::HoverTip(T(TKEY("ndf_weather_offset_tooltip"), "Static shift of the whole generated weather map. Use it to slide a different part of the pattern overhead without changing its shape."));
}

namespace
{
	/// One texture slot of the weather map: a combo over the loaded textures, plus a validity line.
	void DrawNdfTextureChoice(NdfTextureManager& textures, const char* a_label, std::string& a_path, uint32_t a_channels,
		const char* a_emptyLabel = nullptr)
	{
		if (!a_emptyLabel)
			a_emptyLabel = T(TKEY("ndf_none"), "None");
		if (ImGui::BeginCombo(a_label, a_path.empty() ? a_emptyLabel : a_path.c_str())) {
			if (ImGui::Selectable(a_emptyLabel, a_path.empty()))
				a_path.clear();
			for (const auto& choice : textures.ListPaths())
				if (ImGui::Selectable(choice.c_str(), a_path == choice))
					a_path = choice;
			ImGui::EndCombo();
		}
		if (!a_path.empty() && !NdfManager::IsTextureNdf(textures.Query(a_path), a_channels))
			Util::Text::WrappedWarning("%s", T(TKEY("ndf_incompatible_texture"), "Missing or incompatible texture; using generated input (local influences are skipped)."));
	}
}

void NdfManager::DrawNdfSource(NdfSettings& settings, NdfTextureManager& textures)
{
	if (SceneWidgetInterceptor::IsArmed())
		return;
	const char* generatorNames[] = {
		T(TKEY("ndf_type_texture_pair"), "Texture Pair"),
		T(TKEY("ndf_type_procedural"), "Procedural")
	};
	int source = settings.type == NdfType::Texture ? 0 : 1;
	if (ImGui::Combo(T(TKEY("cloud_map_generator"), "Cloud Map Generator"), &source, generatorNames, IM_ARRAYSIZE(generatorNames)))
		settings.type = source == 0 ? NdfType::Texture : NdfType::Procedural;
	ImGui::TextWrapped("%s", GetSettingsHint(settings));
	if (settings.type == NdfType::Texture) {
		DrawNdfTextureChoice(textures, T(TKEY("ndf_height_rg"), "Height RG"), settings.texture.heightPath, 2);
		DrawNdfTextureChoice(textures, T(TKEY("ndf_modeling_rgb"), "Modeling RGB"), settings.texture.modelingPath, 3);
		if (!IsTexturePair({ textures.Query(settings.texture.heightPath), textures.Query(settings.texture.modelingPath) }))
			ImGui::TextWrapped("%s", T(TKEY("ndf_select_both_textures"), "Select matching linear 2D Height RG and Modeling RGB textures; invalid pairs use the procedural cloud map."));
	}
}

void NdfManager::DrawNdfShape(NdfGenerationParameters& parameters)
{
	DrawNdfParameters(parameters);
}

void NdfManager::DrawNdfOverlay(NdfSettings& settings, NdfTextureManager& textures)
{
	ImGui::TextWrapped("%s", T(TKEY("ndf_overlay_hint"), "This overlay repeats with the generated global field; Local Cloud Instances handle world placement."));
	if (!SceneWidgetInterceptor::IsArmed()) {
		DrawNdfTextureChoice(textures, T(TKEY("ndf_height_rg"), "Height RG"), settings.procedural.local.heightPath, 2);
		DrawNdfTextureChoice(textures, T(TKEY("ndf_modeling_rgb"), "Modeling RGB"), settings.procedural.local.modelingPath, 3);
		DrawNdfTextureChoice(textures, T(TKEY("ndf_influence_mask"), "Influence mask R (optional)"), settings.procedural.localMaskPath, 1);
		const char* blendModes[] = {
			T(TKEY("ndf_blend_interpolate"), "Interpolate"),
			T(TKEY("ndf_blend_maximum"), "Maximum")
		};
		int mode = settings.procedural.parameters.localBlendMode == 0u ? 0 : 1;
		if (ImGui::Combo(T(TKEY("ndf_modeling_blend"), "Modeling blend"), &mode, blendModes, IM_ARRAYSIZE(blendModes)))
			settings.procedural.parameters.localBlendMode = static_cast<uint32_t>(mode);
	}
	ImGui::SliderFloat(T(TKEY("ndf_modeling_weight"), "Modeling weight"), &settings.procedural.parameters.localModelingWeight, 0.f, 1.f);
	Util::HoverTip(T(TKEY("ndf_modeling_weight_tooltip"), "How strongly the overlay's Modeling RGB (coverage and cloud types) replaces the generated values, scaled by the influence mask in Interpolate mode."));
	ImGui::SliderFloat(T(TKEY("ndf_height_weight"), "Height weight"), &settings.procedural.parameters.localHeightWeight, 0.f, 1.f);
	Util::HoverTip(T(TKEY("ndf_height_weight_tooltip"), "How strongly the overlay's Height RG replaces the generated cloud bottom and top, scaled by the influence mask."));
	ImGui::DragFloat(T(TKEY("ndf_local_offset_multiplier"), "Local offset multiplier"), &settings.procedural.parameters.localWindScale, 0.01f, -4.f, 4.f);
	Util::HoverTip(T(TKEY("ndf_local_offset_multiplier_tooltip"), "How fast the overlay drifts with the weather offset relative to the generated field. 1 moves with it; 0 keeps the overlay fixed on the map."));
}

void NdfManager::DrawNdfNoise(NdfSettings& settings, NdfTextureManager& textures)
{
	if (SceneWidgetInterceptor::IsArmed())
		return;
	auto& procedural = settings.procedural;
	for (uint32_t index = 0; index < 4; ++index) {
		ImGui::PushID(static_cast<int>(index));
		if (ImGui::TreeNode("Noise", T(TKEY("ndf_noise_input"), "Noise input %u"), index)) {  // i18n-ignore: ImGui ID
			auto& input = procedural.noise[index];
			DrawNdfTextureChoice(textures, T(TKEY("ndf_dds_override"), "DDS override"), input.texturePath, 1, T(TKEY("ndf_generated"), "Generated"));
			auto& noise = input.parameters;
			if (Util::Button(T(TKEY("ndf_reset_noise_parameters"), "Reset noise parameters")))
				noise = ProceduralNdfSettings{}.noise[index].parameters;
			const char* noiseTypes[] = {
				T(TKEY("ndf_noise_alligator"), "Alligator"),
				T(TKEY("ndf_noise_perlin_fbm"), "Perlin fBm"),
				T(TKEY("ndf_noise_perlin_worley"), "Perlin-Worley")
			};
			int type = static_cast<int>(std::min(noise.type, 2u));
			if (ImGui::Combo(T(TKEY("ndf_noise_type"), "Noise type"), &type, noiseTypes, IM_ARRAYSIZE(noiseTypes)))
				noise.type = static_cast<uint32_t>(type);
			Util::HoverTip(T(TKEY("ndf_noise_type_tooltip"), "Alligator gives sharp-edged cellular blobs, Perlin fBm smooth rolling patterns, and Perlin-Worley rounded cells with soft detail."));
			ImGui::InputScalar(T(TKEY("ndf_seed"), "Seed"), ImGuiDataType_U32, &noise.seed);
			const uint32_t one = 1, maxOctaves = 8, maxLacunarity = 4, maxRepetitions = 8;
			ImGui::SliderScalar(T(TKEY("ndf_tile_repetitions"), "Tile repetitions"), ImGuiDataType_U32, &noise.repetitions, &one, &maxRepetitions);
			Util::HoverTip(T(TKEY("ndf_tile_repetitions_tooltip"), "How many times the generated pattern repeats inside the noise texture. Higher values make the repetition more visible."));
			const uint32_t maxFrequency = std::min(128u, kNdfDim / (2u * std::clamp(noise.repetitions, 1u, maxRepetitions)));
			ImGui::SliderScalar(T(TKEY("ndf_base_frequency"), "Base frequency"), ImGuiDataType_U32, &noise.frequency, &one, &maxFrequency);
			Util::HoverTip(T(TKEY("ndf_base_frequency_tooltip"), "Number of noise cells across one tile repetition for the first octave. Higher values give smaller features."));
			ImGui::SliderScalar(T(TKEY("ndf_octaves"), "Octaves"), ImGuiDataType_U32, &noise.octaves, &one, &maxOctaves);
			Util::HoverTip(T(TKEY("ndf_octaves_tooltip"), "Number of progressively finer noise layers summed together. Octaves finer than the texture can resolve are skipped."));
			ImGui::SliderScalar(T(TKEY("ndf_lacunarity"), "Lacunarity"), ImGuiDataType_U32, &noise.lacunarity, &one, &maxLacunarity);
			Util::HoverTip(T(TKEY("ndf_lacunarity_tooltip"), "Frequency multiplier between octaves. 2 doubles the detail with each octave."));
			ImGui::SliderFloat(T(TKEY("ndf_persistence"), "Persistence"), &noise.persistence, 0.f, 1.f);
			Util::HoverTip(T(TKEY("ndf_persistence_tooltip"), "Weight multiplier between octaves. Higher values keep more fine detail; lower values leave smoother, broader shapes."));
			ImGui::SliderFloat(T(TKEY("ndf_contrast"), "Contrast"), &noise.contrast, 0.1f, 8.f);
			Util::HoverTip(T(TKEY("ndf_contrast_tooltip"), "Stretches the noise around its midpoint before the response and bias. Higher values push more of it to full black or white."));
			ImGui::SliderFloat(T(TKEY("ndf_response_exponent"), "Response exponent"), &noise.responseExponent, 0.1f, 8.f);
			Util::HoverTip(T(TKEY("ndf_response_exponent_tooltip"), "Power applied after contrast. Above 1 darkens the low values for sparser peaks; below 1 brightens them."));
			ImGui::SliderFloat(T(TKEY("ndf_bias"), "Bias"), &noise.bias, -1.f, 1.f);
			Util::HoverTip(T(TKEY("ndf_bias_tooltip"), "Value added to the final noise before clamping. Shifts the whole input brighter or darker."));
			ImGui::TreePop();
		}
		ImGui::PopID();
	}
}

void NdfManager::DrawPreview(float a_size)
{
	const char* channels[] = {
		T(TKEY("ndf_preview_off"), "Off"),
		T(TKEY("ndf_preview_coverage_a"), "Coverage A"),
		T(TKEY("ndf_preview_coverage_b"), "Coverage B"),
		T(TKEY("ndf_coverage_gain"), "Coverage gain"),
		T(TKEY("ndf_type_gain"), "Type gain"),
		T(TKEY("ndf_preview_coverage"), "Coverage"),
		T(TKEY("ndf_preview_top_type"), "Top type"),
		T(TKEY("ndf_bottom_type"), "Bottom type"),
		T(TKEY("ndf_preview_bottom_height"), "Bottom height"),
		T(TKEY("ndf_preview_top_height"), "Top height"),
		T(TKEY("ndf_preview_shaping_start"), "Bottom shaping start"),
		T(TKEY("ndf_preview_height_variation"), "Height variation")
	};
	ImGui::Combo(T(TKEY("ndf_preview"), "NDF component"), &preview, channels, IM_ARRAYSIZE(channels));
	if (preview && texPreview && generatedValid && generatedData.preview == static_cast<uint32_t>(preview))
		ImGui::Image(texPreview->srv.get(), { a_size, a_size * texPreview->desc.Height / texPreview->desc.Width });
}

#undef I18N_KEY_PREFIX

bool NdfManager::UpdateNdf(const NdfSettings& settings, NdfTextureManager& textures)
{
	std::array<std::string, 9> paths = {};
	if (settings.type == NdfType::Texture) {
		paths[0] = settings.texture.heightPath;
		paths[1] = settings.texture.modelingPath;
	}
	{
		for (uint32_t i = 0; i < 4; ++i)
			paths[i + 2] = settings.procedural.noise[i].texturePath;
		paths[6] = settings.procedural.local.heightPath;
		paths[7] = settings.procedural.local.modelingPath;
		paths[8] = settings.procedural.localMaskPath;
	}
	for (const auto& path : paths)
		textures.EnsureLoaded(path);
	sourcePaths = std::move(paths);
	// The graph modes generate on the render graph, never with the D3D11 programs.
	const bool graph = ORGCloudMaps::On();
	if ((!graph && (!generatorProgram || !noiseProgram)) || !generatorCb || !noiseCb || !sampler || !texHeight || !texModeling)
		return false;
	auto* context = globals::d3d::context;
	using Input = ORGCloudMaps::Input;
	ORGCloudMaps::Work work;
	// The graph's noise regenerations, applied once the graph takes the work.
	std::array<std::optional<NdfNoiseParameters>, 4> regenerated;
	std::array<ID3D11ShaderResourceView*, 7> sources = {};
	const auto& procedural = settings.procedural;
	for (uint32_t i = 0; i < 4; ++i) {
		const auto& input = procedural.noise[i];
		if (auto* inputTexture = textures.Query(input.texturePath); IsTextureNdf(inputTexture, 1)) {
			sources[i] = inputTexture;
			continue;
		}
		auto data = input.parameters;
		data.type = std::min(data.type, 2u);
		data.repetitions = std::clamp(data.repetitions, 1u, 8u);
		data.frequency = std::clamp(data.frequency, 1u, std::min(128u, kNdfDim / (2u * data.repetitions)));
		data.octaves = std::clamp(data.octaves, 1u, 8u);
		data.lacunarity = std::clamp(data.lacunarity, 1u, 4u);
		data.persistence = FiniteClamp(data.persistence, 0.f, 1.f, 0.5f);
		data.contrast = FiniteClamp(data.contrast, 0.1f, 8.f, 1.f);
		data.bias = FiniteClamp(data.bias, -1.f, 1.f, 0.f);
		data.responseExponent = FiniteClamp(data.responseExponent, 0.1f, 8.f, 1.f);
		data.padding = float2{};
		if ((!noiseValid[i] || std::memcmp(&generatedNoise[i], &data, sizeof(data)) != 0) && graph) {
			auto* texture = noiseTextures[i]->resource.get();
			ORGCloudMaps::Dispatch noise{ .step = std::format("ndf.noise{}", i),
				.order = ORGCloudMaps::kNdfOrder + static_cast<std::int32_t>(i),
				.program = ORGCloudMaps::Program::NdfNoise,
				.inputs = { Input::Uav(texture, 0), Input::Latch() },
				.groups = { (kNdfDim + 7u) >> 3, (kNdfDim + 7u) >> 3, 1 } };
			noise.Constants(data);
			work.dispatches.push_back(std::move(noise));
			work.mips.push_back({ .step = std::format("ndf.noise{}.mips", i), .order = ORGCloudMaps::kNdfOrder + 10 + static_cast<std::int32_t>(i), .texture = texture });
			regenerated[i] = data;
		} else if (!noiseValid[i] || std::memcmp(&generatedNoise[i], &data, sizeof(data)) != 0) {
			noiseCb->Update(data);
			auto* cb = noiseCb->CB();
			auto* uav = noiseTextures[i]->uav.get();
			context->CSSetConstantBuffers(1, 1, &cb);
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->CSSetShader(noiseProgram.get(), nullptr, 0);
			context->Dispatch((kNdfDim + 7u) >> 3, (kNdfDim + 7u) >> 3, 1);
			uav = nullptr;
			cb = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->CSSetConstantBuffers(1, 1, &cb);
			context->CSSetShader(nullptr, nullptr, 0);
			context->GenerateMips(noiseTextures[i]->srv.get());
			++weatherNoiseRevision;
			if (i == 2u)
				++noiseRevision;
			generatedNoise[i] = data;
			noiseValid[i] = true;
			generatedValid = false;
		}
		sources[i] = noiseTextures[i]->srv.get();
	}
	const std::array<std::pair<const std::string*, uint32_t>, 3> localInputs = { { { &procedural.local.modelingPath, 3u }, { &procedural.local.heightPath, 2u }, { &procedural.localMaskPath, 1u } } };
	for (uint32_t i = 0; i < 3; ++i) {
		if (localInputs[i].first->empty())
			continue;
		sources[i + 4] = textures.Query(*localInputs[i].first);
		if (!IsTextureNdf(sources[i + 4], localInputs[i].second))
			sources[i + 4] = nullptr;
	}
	auto data = procedural.parameters;
	data.imported = 0;
	if (settings.type == NdfType::Texture) {
		if (const auto maps = QueryTextures(settings.texture, textures)) {
			sources[4] = maps.modeling;
			sources[5] = maps.height;
			data.imported = 1;
		}
	}
	uint32_t width = kNdfDim, height = kNdfDim;
	if (data.imported) {
		winrt::com_ptr<ID3D11Resource> resource;
		sources[5]->GetResource(resource.put());
		D3D11_TEXTURE2D_DESC desc;
		resource.as<ID3D11Texture2D>()->GetDesc(&desc);
		D3D11_SHADER_RESOURCE_VIEW_DESC view;
		sources[5]->GetDesc(&view);
		width = std::max(desc.Width >> view.Texture2D.MostDetailedMip, 1u);
		height = std::max(desc.Height >> view.Texture2D.MostDetailedMip, 1u);
	}
	if (texHeight->desc.Width != width || texHeight->desc.Height != height) {
		texHeight = CreateNdfTexture(width, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::NdfHeight", false, height);
		texModeling = CreateNdfTexture(width, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::NdfModeling", false, height);
		texPreview = nullptr;
		generatedValid = false;
	}
	data.preview = static_cast<uint32_t>(preview);
	if (preview && !texPreview)
		texPreview = CreateNdfTexture(width, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::NdfPreview", false, height);
	for (auto* layer : { &data.primary, &data.secondary, &data.coverageGain, &data.modeling, &data.modelingGain, &data.heightVariation }) {
		layer->noise = std::min(layer->noise, 4u);
		layer->frequency = FiniteClamp(layer->frequency, 0.f, 64.f, 1.f);
		layer->exponent = FiniteClamp(layer->exponent, 0.01f, 8.f, 1.f);
		layer->offset.x = FiniteClamp(layer->offset.x, -10000.f, 10000.f, 0.f);
		layer->offset.y = FiniteClamp(layer->offset.y, -10000.f, 10000.f, 0.f);
		layer->padding0 = 0.f;
		layer->padding1 = float2{};
		SanitizeRange(layer->range);
	}
	SanitizeRange(data.bottomTypeRange);
	SanitizeRange(data.heightAuxiliaryRange);
	data.baseHeight.x = FiniteClamp(data.baseHeight.x, 0.f, 1.f, 0.f);
	data.baseHeight.y = FiniteClamp(data.baseHeight.y, 0.f, 1.f, 0.95f);
	data.bottomTypeExponent = FiniteClamp(data.bottomTypeExponent, 0.01f, 8.f, 1.f);
	data.heightFromCoverage = data.heightFromCoverage != 0u ? 1u : 0u;
	data.localBlendMode = data.localBlendMode != 0u ? 1u : 0u;
	data.localModelingWeight = sources[4] ? FiniteClamp(data.localModelingWeight, 0.f, 1.f, 1.f) : 0.f;
	data.localHeightWeight = sources[5] ? FiniteClamp(data.localHeightWeight, 0.f, 1.f, 1.f) : 0.f;
	data.localWindScale = FiniteClamp(data.localWindScale, -4.f, 4.f, 1.f);
	data.windOffset.x = FiniteClamp(data.windOffset.x, -1e7f, 1e7f, 0.f);
	data.windOffset.y = FiniteClamp(data.windOffset.y, -1e7f, 1e7f, 0.f);
	data.hasLocalMask = sources[6] ? 1u : 0u;
	data.padding = float3{};
	auto previousData = generatedData;
	previousData.preview = data.preview;
	// A regenerated noise input changes the maps, as D3D11's generatedValid = false does.
	const bool noiseRegenerated = std::ranges::any_of(regenerated, [](const auto& a_noise) { return a_noise.has_value(); });
	const bool changed = !generatedValid || noiseRegenerated || sources != generatedSources || textureRevision != textures.revision || std::memcmp(&previousData, &data, sizeof(data)) != 0;
	if (!changed && generatedData.preview == data.preview)
		return false;
	if (graph) {
		ORGCloudMaps::Dispatch generate{ .step = "ndf.generate",
			.order = ORGCloudMaps::kNdfOrder + 20,
			.program = ORGCloudMaps::Program::NdfGenerate,
			.inputs = { Input::Srv(sources[0]), Input::Srv(sources[1]), Input::Srv(sources[2]), Input::Srv(sources[3]), Input::Srv(sources[4]),
				Input::Srv(sources[5]), Input::Srv(sources[6]), Input::Uav(texHeight->resource.get(), 0), Input::Uav(texModeling->resource.get(), 0),
				preview ? Input::Uav(texPreview->resource.get(), 0) : Input::Srv(nullptr), Input::SamplerOf(ORGCloudMaps::Sampler::WrapLinear), Input::Latch() },
			.groups = { (width + 7u) >> 3, (height + 7u) >> 3, 1 } };
		generate.Constants(data);
		work.dispatches.push_back(std::move(generate));
		work.owner = "ndf";
		ORGCloudMaps::Get().Submit(std::move(work));
		for (uint32_t i = 0; i < regenerated.size(); ++i) {
			if (!regenerated[i])
				continue;
			++weatherNoiseRevision;
			if (i == 2u)
				++noiseRevision;
			generatedNoise[i] = *regenerated[i];
			noiseValid[i] = true;
		}
	} else {
		generatorCb->Update(data);
		auto* cb = generatorCb->CB();
		auto* samp = sampler.get();
		winrt::com_ptr<ID3D11SamplerState> previousSampler;
		context->CSGetSamplers(0, 1, previousSampler.put());
		ID3D11UnorderedAccessView* uavs[3] = { texHeight->uav.get(), texModeling->uav.get(), preview ? texPreview->uav.get() : nullptr };
		context->CSSetConstantBuffers(1, 1, &cb);
		context->CSSetSamplers(0, 1, &samp);
		context->CSSetShaderResources(0, static_cast<uint32_t>(sources.size()), sources.data());
		context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		context->CSSetShader(generatorProgram.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::CloudNdf");
		context->Dispatch((width + 7u) >> 3, (height + 7u) >> 3, 1);
		globals::profiler->EndPass();
		ID3D11ShaderResourceView* nullSrvs[7] = {};
		ID3D11UnorderedAccessView* nullUavs[3] = {};
		context->CSSetShaderResources(0, 7, nullSrvs);
		context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
		cb = nullptr;
		context->CSSetConstantBuffers(1, 1, &cb);
		context->CSSetShader(nullptr, nullptr, 0);
		samp = previousSampler.get();
		context->CSSetSamplers(0, 1, &samp);
	}
	generatedData = data;
	generatedSources = sources;
	textureRevision = textures.revision;
	if (changed)
		++generatedRevision;
	if (noiseInputs[2] != sources[2])
		++noiseRevision;
	if (!std::equal(noiseInputs.begin(), noiseInputs.end(), sources.begin()))
		++weatherNoiseRevision;
	std::copy_n(sources.begin(), 4, noiseInputs.begin());
	for (size_t i = 0; i < noiseInputs.size(); ++i)
		noiseInputResources[i].copy_from(noiseInputs[i]);
	generatedValid = true;
	return changed;
}

bool NdfManager::IsTextureNdf(ID3D11ShaderResourceView* srv, uint32_t channels)
{
	if (!srv)
		return false;
	D3D11_SHADER_RESOURCE_VIEW_DESC desc;
	srv->GetDesc(&desc);
	if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
		return false;
	return IsLinearFormat(desc.Format, channels);
}

bool NdfManager::IsLinearFormat(DXGI_FORMAT format, uint32_t channels)
{
	switch (format) {
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_R16_UNORM:
	case DXGI_FORMAT_R16_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_BC4_UNORM:
		return channels <= 1u;
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R16G16_UNORM:
	case DXGI_FORMAT_R16G16_FLOAT:
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_BC5_UNORM:
		return channels <= 2u;
	case DXGI_FORMAT_R32G32B32_FLOAT:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
		return channels <= 3u;
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_R16G16B16A16_UNORM:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_BC1_UNORM:
	case DXGI_FORMAT_BC2_UNORM:
	case DXGI_FORMAT_BC3_UNORM:
	case DXGI_FORMAT_BC7_UNORM:
		return true;
	default:
		return false;
	}
}

bool NdfManager::IsTexturePair(NdfTextureSet maps)
{
	if (!IsTextureNdf(maps.height, 2) || !IsTextureNdf(maps.modeling, 3))
		return false;
	auto dimensions = [](ID3D11ShaderResourceView* srv) {
		D3D11_SHADER_RESOURCE_VIEW_DESC view;
		srv->GetDesc(&view);
		winrt::com_ptr<ID3D11Resource> resource;
		srv->GetResource(resource.put());
		D3D11_TEXTURE2D_DESC desc;
		resource.as<ID3D11Texture2D>()->GetDesc(&desc);
		return std::pair{ std::max(desc.Width >> view.Texture2D.MostDetailedMip, 1u), std::max(desc.Height >> view.Texture2D.MostDetailedMip, 1u) };
	};
	return dimensions(maps.height) == dimensions(maps.modeling);
}

NdfTextureSet NdfManager::QueryTextures(const TexNdfSettings& settings, NdfTextureManager& textures)
{
	NdfTextureSet maps{ textures.Query(settings.heightPath), textures.Query(settings.modelingPath) };
	return IsTexturePair(maps) ? maps : NdfTextureSet{};
}

NdfTextureSet NdfManager::GetNdf(const NdfSettings& settings, NdfTextureManager& textures)
{
	if (!generatedValid || !texHeight || !texModeling)
		return {};
	if (settings.type == NdfType::Texture && generatedData.imported) {
		if (const auto maps = QueryTextures(settings.texture, textures); maps && maps.height == generatedSources[5] && maps.modeling == generatedSources[4])
			return { texHeight->srv.get(), maps.modeling };
		return {};
	}
	return { texHeight->srv.get(), texModeling->srv.get() };
}

CirrusSettings::CirrusSettings()
{
	weather.states.push_back({ { "value", CirrusWeatherState{} }, { "weight", 1.f } });
}

MidCloudSettings::MidCloudSettings()
{
	weather.states.push_back({ { "value", MidCloudWeatherState{} }, { "weight", 1.f } });
}

float2 MidCloudSettings::GetAltitudeRange() const
{
	const float base = FiniteClamp(altitude, 100.f, 16000.f, 3500.f);
	const float span = FiniteClamp(thickness, 100.f, 4000.f, 800.f);
	const float lift = span * FiniteClamp(bands.displacement, 0.f, 0.5f, 0.f);
	return { base - lift, base + span + lift };
}

void MidCloudMapManager::SetupResources()
{
	parameters = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<Parameters>(), "PhysicalSky::MiddleCloudWeatherConstants");
	for (auto& map : maps)
		map = CreateNdfTexture(512, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::MiddleCloudWeather");
	D3D11_SAMPLER_DESC desc{};
	desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	desc.MaxLOD = D3D11_FLOAT32_MAX;
	sampler = nullptr;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&desc, sampler.put()));
	Util::SetResourceName(sampler.get(), "PhysicalSky::MiddleCloudWeatherSampler");
}

void MidCloudMapManager::CompileShaders(Util::AsyncShaderSet& a_shaders)
{
	valid = false;
	output = nullptr;
	a_shaders.Add(shader, L"Data\\Shaders\\PhysicalSky\\MidCloudGenerate.cs.hlsl");
}

bool MidCloudMapManager::Update(const MidCloudSettings& settings, NdfTextureManager& textures, const NdfManager& ndf)
{
	const bool graph = ORGCloudMaps::On();
	if ((!graph && !shader) || !parameters || !sampler || !maps[0] || !maps[1] ||
		std::ranges::any_of(ndf.GetNoiseInputs(), [](auto* source) { return !source; })) {
		valid = false;
		return false;
	}
	// Compared with the last map's copies before the weather is parsed: an unchanged map parsed it, and asked for its
	// textures, when it was made.
	if (valid && key.Matches(settings.weather, settings.heightPower, settings.bands.displacement) && textureRevision == textures.revision &&
		noiseRevision == ndf.GetWeatherNoiseRevision())
		return false;
	std::vector<std::pair<MidCloudWeatherState, float>> states;
	for (const auto& endpoint : settings.weather.states) {
		try {
			const float weight = endpoint.at("weight").get<float>();
			if (!std::isfinite(weight) || weight <= 0.f)
				continue;
			auto state = endpoint.at("value").get<MidCloudWeatherState>();
			textures.EnsureLoaded(state.localMap);
			states.emplace_back(std::move(state), weight);
		} catch (const nlohmann::json::exception&) {}
	}
	if (graph) {
		if (!UpdateGraph(settings, textures, ndf, states))
			return false;
		key.Set(settings.weather, settings.heightPower, settings.bands.displacement);
		textureRevision = textures.revision;
		noiseRevision = ndf.GetWeatherNoiseRevision();
		valid = true;
		return true;
	}
	auto* context = globals::d3d::context;
	winrt::com_ptr<ID3D11SamplerState> previousSampler;
	context->CSGetSamplers(0, 1, previousSampler.put());
	auto* cb = parameters->CB();
	auto* sampling = sampler.get();
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, 1, &sampling);
	context->CSSetShader(shader.get(), nullptr, 0);
	ID3D11ShaderResourceView* previous = nullptr;
	ID3D11ShaderResourceView* nullSources[6] = {};
	uint32_t target = 0;
	for (const auto& [state, weight] : states) {
		auto* local = textures.Query(state.localMap);
		if (!NdfManager::IsTextureNdf(local, 3))
			local = nullptr;
		Parameters data{
			.weather = { state.layers[0], state.layers[1], state.secondaryCoverage, state.coverageGain, state.thicknessVariation },
			.localWeight = local ? FiniteClamp(state.localWeight, 0.f, 1.f, 0.f) : 0.f,
			.localBlendMode = std::min(state.localBlendMode, 1u),
			.weight = std::clamp(weight, 0.f, 1.f),
			.hasPrevious = previous ? 1u : 0u,
			.shape = { FiniteClamp(settings.heightPower, 0.25f, 4.f, 1.f), FiniteClamp(settings.bands.displacement, 0.f, .5f, 0.f), 0.f, 0.f }
		};
		for (auto& layer : data.weather) {
			layer.noise = std::min(layer.noise, 4u);
			layer.frequency = FiniteClamp(layer.frequency, 0.f, 64.f, 1.f);
			layer.offset.x = FiniteClamp(layer.offset.x, -10000.f, 10000.f, 0.f);
			layer.offset.y = FiniteClamp(layer.offset.y, -10000.f, 10000.f, 0.f);
			SanitizeRange(layer.range, false);
		}
		parameters->Update(data);
		std::array<ID3D11ShaderResourceView*, 6> sources{};
		std::copy(ndf.GetNoiseInputs().begin(), ndf.GetNoiseInputs().end(), sources.begin());
		sources[4] = local;
		sources[5] = previous;
		auto* uav = maps[target]->uav.get();
		context->CSSetShaderResources(0, 6, sources.data());
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->Dispatch(64, 64, 1);
		uav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShaderResources(0, 6, nullSources);
		previous = maps[target]->srv.get();
		target ^= 1u;
	}
	if (!previous) {
		const float empty[4] = {};
		context->ClearUnorderedAccessViewFloat(maps[0]->uav.get(), empty);
		previous = maps[0]->srv.get();
	}
	cb = nullptr;
	sampling = previousSampler.get();
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, 1, &sampling);
	context->CSSetShader(nullptr, nullptr, 0);
	output.copy_from(previous);
	key.Set(settings.weather, settings.heightPower, settings.bands.displacement);
	textureRevision = textures.revision;
	noiseRevision = ndf.GetWeatherNoiseRevision();
	valid = true;
	return true;
}

bool MidCloudMapManager::UpdateGraph(const MidCloudSettings& settings, NdfTextureManager& textures, const NdfManager& ndf,
	const std::vector<std::pair<MidCloudWeatherState, float>>& states)
{
	using Input = ORGCloudMaps::Input;
	ORGCloudMaps::Work work;
	const auto& noise = ndf.GetNoiseInputs();
	const auto count = static_cast<uint32_t>(states.size());
	// The last state always writes maps[0], so the cloud renderer reads one texture whatever the count.
	const auto targetOf = [&](uint32_t a_index) { return (count - 1u - a_index) & 1u; };
	const auto add = [&](std::string a_step, std::int32_t a_order, const Parameters& a_data, ID3D11ShaderResourceView* a_local, uint32_t a_target,
						 ID3D11ShaderResourceView* a_previous) {
		ORGCloudMaps::Dispatch step{ .step = std::move(a_step),
			.order = a_order,
			.program = ORGCloudMaps::Program::MidCloud,
			.inputs = { Input::Srv(noise[0]), Input::Srv(noise[1]), Input::Srv(noise[2]), Input::Srv(noise[3]), Input::Srv(a_local), Input::Srv(a_previous),
				Input::Uav(maps[a_target]->resource.get(), 0), Input::SamplerOf(ORGCloudMaps::Sampler::WrapLinear), Input::Latch() },
			.groups = { 64, 64, 1 } };
		step.Constants(a_data);
		work.dispatches.push_back(std::move(step));
	};
	for (uint32_t i = 0; i < count; ++i) {
		const auto& [state, weight] = states[i];
		auto* local = textures.Query(state.localMap);
		if (!NdfManager::IsTextureNdf(local, 3))
			local = nullptr;
		Parameters data{
			.weather = { state.layers[0], state.layers[1], state.secondaryCoverage, state.coverageGain, state.thicknessVariation },
			.localWeight = local ? FiniteClamp(state.localWeight, 0.f, 1.f, 0.f) : 0.f,
			.localBlendMode = std::min(state.localBlendMode, 1u),
			.weight = std::clamp(weight, 0.f, 1.f),
			.hasPrevious = i ? 1u : 0u,
			.shape = { FiniteClamp(settings.heightPower, 0.25f, 4.f, 1.f), FiniteClamp(settings.bands.displacement, 0.f, .5f, 0.f), 0.f, 0.f }
		};
		for (auto& layer : data.weather) {
			layer.noise = std::min(layer.noise, 4u);
			layer.frequency = FiniteClamp(layer.frequency, 0.f, 64.f, 1.f);
			layer.offset.x = FiniteClamp(layer.offset.x, -10000.f, 10000.f, 0.f);
			layer.offset.y = FiniteClamp(layer.offset.y, -10000.f, 10000.f, 0.f);
			SanitizeRange(layer.range, false);
		}
		const uint32_t target = targetOf(i);
		add(std::format("middle.{}.{}", i, target), ORGCloudMaps::kWeatherOrder + static_cast<std::int32_t>(i), data, local, target,
			i ? maps[target ^ 1u]->srv.get() : nullptr);
	}
	// D3D11 clears the map. A zero weight with no previous map writes zeros.
	if (!count)
		add("middle.empty", ORGCloudMaps::kWeatherOrder, Parameters{ .weight = 0.f, .shape = { 1.f, 0.f, 0.f, 0.f } }, nullptr, 0, nullptr);
	work.owner = "middle";
	ORGCloudMaps::Get().Submit(std::move(work));
	output.copy_from(maps[0]->srv.get());
	return true;
}

void CirrusMapManager::SetupResources()
{
	generationCb = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<GenerationParameters>());
	for (auto& texture : texWeather)
		texture = CreateNdfTexture(kDimension, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::CirrusWeather", true);
	D3D11_SAMPLER_DESC desc{
		.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
		.AddressU = D3D11_TEXTURE_ADDRESS_WRAP,
		.AddressV = D3D11_TEXTURE_ADDRESS_WRAP,
		.AddressW = D3D11_TEXTURE_ADDRESS_WRAP,
		.ComparisonFunc = D3D11_COMPARISON_NEVER,
		.MinLOD = 0.f,
		.MaxLOD = D3D11_FLOAT32_MAX
	};
	sampler = nullptr;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&desc, sampler.put()));
}

void CirrusMapManager::CompileShaders(Util::AsyncShaderSet& a_shaders)
{
	generatedValid = false;
	outputs = {};
	for (auto& resource : outputResources)
		resource = nullptr;
	a_shaders.Add(weatherProgram, L"Data\\Shaders\\PhysicalSky\\CirrusGenerate.cs.hlsl", {}, "generateWeather");
}

bool CirrusMapManager::ShadersReady(const CirrusSettings&) const
{
	// The graph modes generate on the render graph, never with the D3D11 program.
	return (weatherProgram || ORGCloudMaps::On()) && generationCb && sampler && texWeather[0] && texWeather[1];
}

bool CirrusMapManager::UpdateGraph(const std::vector<CirrusWeatherState>& states, const std::vector<float>& weights, float2 wind, NdfTextureManager& textures,
	const NdfManager& ndf)
{
	using Input = ORGCloudMaps::Input;
	ORGCloudMaps::Work work;
	const auto& noise = ndf.GetNoiseInputs();
	const auto count = static_cast<uint32_t>(states.size());
	// The last state always writes texWeather[0], which takes the mips and is the output whatever the count.
	const auto targetOf = [&](uint32_t a_index) { return (count - 1u - a_index) & 1u; };
	const auto add = [&](std::string a_step, std::int32_t a_order, const GenerationParameters& a_data, ID3D11ShaderResourceView* a_local, uint32_t a_target,
						 ID3D11ShaderResourceView* a_previous) {
		ORGCloudMaps::Dispatch step{ .step = std::move(a_step),
			.order = a_order,
			.program = ORGCloudMaps::Program::Cirrus,
			.inputs = { Input::Srv(noise[0]), Input::Srv(noise[1]), Input::Srv(noise[2]), Input::Srv(noise[3]), Input::Srv(a_local), Input::Srv(a_previous),
				Input::Uav(texWeather[a_target]->resource.get(), 0), Input::SamplerOf(ORGCloudMaps::Sampler::WrapLinear), Input::Latch() },
			.groups = { (kDimension + 7u) >> 3, (kDimension + 7u) >> 3, 1 } };
		step.Constants(a_data);
		work.dispatches.push_back(std::move(step));
	};
	for (uint32_t i = 0; i < count; ++i) {
		const auto& state = states[i];
		auto* local = textures.Query(state.localMap);
		if (!NdfManager::IsTextureNdf(local, 3))
			local = nullptr;
		GenerationParameters data{
			.weather = state.layers,
			.windOffset = wind,
			.localWeight = local ? FiniteClamp(state.localWeight, 0.f, 1.f, 0.f) : 0.f,
			.localWindScale = FiniteClamp(state.localWindScale, 0.f, 16.f, 1.f),
			.localBlendMode = std::min(state.localBlendMode, 1u),
			.weight = weights[i],
			.hasPrevious = i ? 1u : 0u
		};
		for (auto& layer : data.weather) {
			layer.noise = std::min(layer.noise, 4u);
			layer.frequency = FiniteClamp(layer.frequency, 0.f, 64.f, 1.f);
			layer.offset.x = FiniteClamp(layer.offset.x, -10000.f, 10000.f, 0.f);
			layer.offset.y = FiniteClamp(layer.offset.y, -10000.f, 10000.f, 0.f);
			SanitizeRange(layer.range);
		}
		const uint32_t target = targetOf(i);
		add(std::format("cirrus.{}.{}", i, target), ORGCloudMaps::kWeatherOrder + 100 + static_cast<std::int32_t>(i), data, local, target,
			i ? texWeather[target ^ 1u]->srv.get() : nullptr);
	}
	// D3D11 clears the map. A zero weight with no previous map writes zeros.
	if (!count)
		add("cirrus.empty", ORGCloudMaps::kWeatherOrder + 100, GenerationParameters{ .weight = 0.f }, nullptr, 0, nullptr);
	work.mips.push_back({ .step = "cirrus.mips", .order = ORGCloudMaps::kWeatherOrder + 190, .texture = texWeather[0]->resource.get() });
	work.owner = "cirrus";
	ORGCloudMaps::Get().Submit(std::move(work));
	return true;
}

CirrusTextureSet CirrusMapManager::GetTextures() const
{
	return outputs;
}

bool CirrusMapManager::Update(const CirrusSettings& settings, NdfTextureManager& textures, const NdfManager& ndf)
{
	if (!ShadersReady(settings))
		return false;
	const std::string patternPath = "Data/Textures/PhysicalSky/cirrus.dds";
	textures.EnsureLoaded(patternPath);
	const float uvSize = settings.GetUvSize();
	const auto weatherWind = ndf.GetWeatherOffset();
	const float2 wind = { weatherWind.x / uvSize, weatherWind.y / uvSize };
	// Compared with the last maps' copies before the weather is parsed: unchanged maps parsed it, and asked for its
	// textures, when they were made.
	if (generatedValid && generatedKey.Matches(settings.weather, uvSize) && generatedRevision == textures.revision &&
		noiseRevision == ndf.GetRevision() && generatedWind.x == wind.x && generatedWind.y == wind.y)
		return false;
	std::vector<CirrusWeatherState> states;
	std::vector<float> weights;
	for (const auto& endpoint : settings.weather.states) {
		try {
			const float weight = endpoint.at("weight").get<float>();
			if (!std::isfinite(weight) || weight <= 0.f)
				continue;
			auto state = endpoint.at("value").get<CirrusWeatherState>();
			textures.EnsureLoaded(state.localMap);
			states.push_back(std::move(state));
			weights.push_back(weight);
		} catch (const nlohmann::json::exception&) {
		}
	}
	const bool hadOutputs = bool(outputs);
	outputs = {};
	for (auto& resource : outputResources)
		resource = nullptr;
	auto* patterns = textures.Query(patternPath);
	if (!NdfManager::IsTextureNdf(patterns, 3)) {
		generatedValid = false;
		return hadOutputs;
	}
	if (std::ranges::any_of(ndf.GetNoiseInputs(), [](auto* input) { return !input; })) {
		generatedValid = false;
		return hadOutputs;
	}
	if (ORGCloudMaps::On()) {
		if (!UpdateGraph(states, weights, wind, textures, ndf)) {
			// Not taken: the outputs come back next frame, when the update runs again.
			generatedValid = false;
			return hadOutputs;
		}
		outputs = { texWeather[0]->srv.get(), patterns };
		outputResources[0].copy_from(outputs.weather);
		outputResources[1].copy_from(outputs.patterns);
		generatedKey.Set(settings.weather, uvSize);
		generatedWind = wind;
		generatedRevision = textures.revision;
		noiseRevision = ndf.GetRevision();
		generatedValid = true;
		return true;
	}
	auto* context = globals::d3d::context;
	auto* cb = generationCb->CB();
	auto* samp = sampler.get();
	winrt::com_ptr<ID3D11SamplerState> previousSampler;
	context->CSGetSamplers(0, 1, previousSampler.put());
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, 1, &samp);
	context->CSSetShader(weatherProgram.get(), nullptr, 0);
	ID3D11ShaderResourceView* previous = nullptr;
	ID3D11ShaderResourceView* nullSrvs[6] = {};
	uint32_t target = 0;
	for (size_t i = 0; i < states.size(); ++i) {
		const auto& state = states[i];
		auto* local = textures.Query(state.localMap);
		if (!NdfManager::IsTextureNdf(local, 3))
			local = nullptr;
		GenerationParameters data{
			.weather = state.layers,
			.windOffset = wind,
			.localWeight = local ? FiniteClamp(state.localWeight, 0.f, 1.f, 0.f) : 0.f,
			.localWindScale = FiniteClamp(state.localWindScale, 0.f, 16.f, 1.f),
			.localBlendMode = std::min(state.localBlendMode, 1u),
			.weight = weights[i],
			.hasPrevious = previous ? 1u : 0u
		};
		for (auto& layer : data.weather) {
			layer.noise = std::min(layer.noise, 4u);
			layer.frequency = FiniteClamp(layer.frequency, 0.f, 64.f, 1.f);
			layer.offset.x = FiniteClamp(layer.offset.x, -10000.f, 10000.f, 0.f);
			layer.offset.y = FiniteClamp(layer.offset.y, -10000.f, 10000.f, 0.f);
			SanitizeRange(layer.range);
		}
		generationCb->Update(data);
		std::array<ID3D11ShaderResourceView*, 6> sources = {};
		std::copy(ndf.GetNoiseInputs().begin(), ndf.GetNoiseInputs().end(), sources.begin());
		sources[4] = local;
		sources[5] = previous;
		context->CSSetShaderResources(0, 6, sources.data());
		auto* uav = texWeather[target]->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->Dispatch((kDimension + 7u) >> 3, (kDimension + 7u) >> 3, 1);
		uav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShaderResources(0, 6, nullSrvs);
		previous = texWeather[target]->srv.get();
		target ^= 1u;
	}
	if (!previous) {
		const float empty[4] = {};
		context->ClearUnorderedAccessViewFloat(texWeather[0]->uav.get(), empty);
		previous = texWeather[0]->srv.get();
	}
	context->GenerateMips(previous);
	cb = nullptr;
	samp = previousSampler.get();
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, 1, &samp);
	context->CSSetShader(nullptr, nullptr, 0);
	outputs = { previous, patterns };
	outputResources[0].copy_from(outputs.weather);
	outputResources[1].copy_from(outputs.patterns);
	generatedKey.Set(settings.weather, uvSize);
	generatedWind = wind;
	generatedRevision = textures.revision;
	noiseRevision = ndf.GetRevision();
	generatedValid = true;
	return true;
}

#define I18N_KEY_PREFIX "feature.physical_sky."

static bool DrawWeatherNoise(const char* label, CirrusNoiseLayer& layer, bool normalizedOutput = true)
{
	if (!ImGui::TreeNode(label))
		return false;
	bool changed = ImGui::DragFloat2(T(TKEY("ndf_input_interval"), "Input interval"), &layer.range.x, 0.01f, -1.f, 1.f);
	NdfLayerTips::InputInterval();
	changed |= ImGui::DragFloat2(T(TKEY("ndf_output_interval"), "Output interval"), &layer.range.z, 0.01f, 0.f, normalizedOutput ? 1.f : 0.f);
	NdfLayerTips::OutputInterval();
	changed |= ImGui::DragFloat(T(TKEY("ndf_frequency"), "Frequency"), &layer.frequency, 0.05f, 0.f, 64.f);
	NdfLayerTips::Frequency();
	changed |= ImGui::DragFloat2(T(TKEY("ndf_offset"), "Offset"), &layer.offset.x, 0.005f);
	NdfLayerTips::Offset();
	const char* slots[] = { "0", "1", "2", "3", T(TKEY("ndf_noise_slot_zero"), "Zero") };
	int slot = static_cast<int>(std::min(layer.noise, 4u));
	if (ImGui::Combo(T(TKEY("ndf_noise_slot"), "Noise slot"), &slot, slots, IM_ARRAYSIZE(slots))) {
		layer.noise = static_cast<uint32_t>(slot);
		changed = true;
	}
	NdfLayerTips::NoiseSlot();
	ImGui::TreePop();
	return changed;
}

template <bool middle>
static void DrawLayerWeatherState(SceneBlend& weather, NdfTextureManager& textures)
{
	using WeatherState = std::conditional_t<middle, MidCloudWeatherState, CirrusWeatherState>;
	if (!ImGui::TreeNode(middle ? T(TKEY("middle_weather"), "Middle cloud weather") : T(TKEY("cirrus_weather_settings"), "Cirrus weather")))
		return;
	if constexpr (middle)
		globals::features::physicalSky.DrawCloudWeatherPreview(true);
	if constexpr (!middle) {
		ImGui::TextWrapped("%s", T(TKEY("cirrus_scene_hint"), "Each scene stores coverage, type and an optional local map. Weather and time transitions blend the generated maps, including changes of noise input or local texture."));
		ImGui::TextWrapped("%s", T(TKEY("cirrus_shared_noise"), "Uses the four inputs under Shared Noise & Textures > Weather Noise."));
	}
	const auto* armed = SceneWidgetInterceptor::GetArmedContext();
	const bool scene = armed && !armed->baseline;
	auto* manager = SceneSettingsManager::GetSingleton();
	const SceneSettingsManager::SettingIdentity identity{ "PhysicalSky", { "cloudLayer", middle ? "middle" : "cirrus" }, "weather" };
	std::optional<size_t> entryIndex;
	nlohmann::json value = weather;
	bool editable = true;
	if (scene) {
		entryIndex = manager->FindContextUserEntry(armed->contextId, identity.featureShortName, identity.settingPath, identity.settingKey);
		const auto entries = manager->GetContextEntries(armed->contextId);
		const bool active = entryIndex && *entryIndex < entries.size() && !entries[*entryIndex].deleted;
		if (active) {
			value = entries[*entryIndex].value;
			editable = !entries[*entryIndex].paused;
		} else {
			if (Util::Button(middle ? T(TKEY("middle_scene_override"), "Override middle cloud weather in this scene") : T(TKEY("cirrus_scene_override"), "Override cirrus weather in this scene"))) {
				if (entryIndex)
					manager->ClearContextTombstone(armed->contextId, identity.featureShortName, identity.settingPath, identity.settingKey);
				manager->AddContextSetting(armed->contextId, identity.featureShortName, identity.settingPath, identity.settingKey);
			}
			ImGui::TreePop();
			return;
		}
		if (Util::Button(T(TKEY("local_ndf_scene_inherit"), "Remove override / inherit"))) {
			manager->RemoveContextSetting(armed->contextId, *entryIndex);
			ImGui::TreePop();
			return;
		}
	}
	WeatherState state;
	if (SceneBlend::IsValid(value) && !value["states"].empty()) {
		const auto endpoint = std::max_element(value["states"].begin(), value["states"].end(), [](const auto& lhs, const auto& rhs) {
			return lhs["weight"].template get<float>() < rhs["weight"].template get<float>();
		});
		try {
			state = (*endpoint)["value"].template get<WeatherState>();
		} catch (const nlohmann::json::exception&) {
		}
		if (value["states"].size() > 1)
			ImGui::TextWrapped("%s", T(TKEY("cirrus_edit_mixed"), "A transition is active. Editing captures the strongest endpoint as a single weather state."));
	}
	ImGui::BeginDisabled(!editable);
	bool changed = DrawWeatherNoise(middle ? T(TKEY("ndf_primary_coverage"), "Primary coverage") : T(TKEY("cirrus_coverage"), "Cirrus Coverage"), state.layers[0], !middle);
	if constexpr (middle) {
		changed |= DrawWeatherNoise(T(TKEY("ndf_secondary_coverage"), "Secondary coverage"), state.secondaryCoverage, false);
		changed |= DrawWeatherNoise(T(TKEY("ndf_coverage_gain"), "Coverage gain"), state.coverageGain, false);
		changed |= DrawWeatherNoise(T(TKEY("middle_thickness_variation"), "Thickness variation (fraction of layer height)"), state.thicknessVariation, false);
	}
	changed |= DrawWeatherNoise(middle ? T(TKEY("middle_type"), "Cloud Type (As to Ac)") : T(TKEY("cirrus_type"), "Cirrus Type"), state.layers[1]);
	changed |= ImGui::InputText(T(TKEY("cirrus_local_map"), "Local coverage / type / mask RGB"), &state.localMap);
	if constexpr (!middle)
		ImGui::TextWrapped("%s", T(TKEY("cirrus_local_hint"), "Optional linear RGB DDS: R coverage, G type, B blend mask. Repeats every 16384 m multiplied by Cirrus UV Size. Leave the path empty to use no local map."));
	changed |= ImGui::SliderFloat(T(TKEY("cirrus_local_weight"), "Local map influence"), &state.localWeight, 0.f, 1.f);
	Util::HoverTip(T(TKEY("cirrus_local_weight_tooltip"), "How strongly the local map's coverage and type replace the generated ones. With Interpolate, the map's blue channel scales it further."));
	if (!middle) {
		changed |= ImGui::SliderFloat(T(TKEY("cirrus_local_wind"), "Local map wind scale"), &state.localWindScale, 0.f, 16.f);
		Util::HoverTip(T(TKEY("cirrus_local_wind_tooltip"), "How fast the local map drifts with the wind relative to the generated weather. 0 keeps it fixed."));
	}
	const char* modes[] = { T(TKEY("local_ndf_interpolate"), "Interpolate"), T(TKEY("local_ndf_maximum"), "Maximum") };
	int mode = static_cast<int>(std::min(state.localBlendMode, 1u));
	if (ImGui::Combo(T(TKEY("cirrus_local_blend"), "Local map blend"), &mode, modes, 2)) {
		state.localBlendMode = static_cast<uint32_t>(mode);
		changed = true;
	}
	Util::HoverTip(T(TKEY("cirrus_local_blend_tooltip"), "Interpolate fades toward the local map, so it can also clear clouds. Maximum keeps the larger of the two values and never clears clouds."));
	ImGui::EndDisabled();
	textures.EnsureLoaded(state.localMap);
	if (!state.localMap.empty() && !NdfManager::IsTextureNdf(textures.Query(state.localMap), 3))
		Util::Text::WrappedWarning("%s", T(TKEY("cirrus_local_missing"), "Missing or incompatible local map; using the generated coverage and type."));
	if (changed && editable) {
		SceneBlend selection;
		selection.states.push_back({ { "value", state }, { "weight", 1.f } });
		if (scene && entryIndex) {
			const SceneSettingsManager::EntryValueUpdate update{ *entryIndex, selection };
			manager->UpdateContextEntryValues(armed->contextId, { &update, 1 }, true);
		} else {
			weather = selection;
			manager->RecordBaselineEdit(identity, selection);
		}
	}
	ImGui::TreePop();
}

void CirrusMapManager::DrawSettings(CirrusSettings& cirrus, CloudLightingSettings& lighting, NdfTextureManager& textures)
{
	ImGui::Checkbox(T(TKEY("enable_cirrus"), "Enable Cirrus"), &cirrus.enabled);
	ImGui::SliderFloat(T(TKEY("cirrus_density_scale"), "Cirrus Density Scale"), &cirrus.densityScale, 0.f, 4.f, "%.3f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("cloud_layer_fade_hint"), "Set density to zero to hide this layer in a scene. Density blends smoothly between weathers; keep the layer enabled in the global settings."));
	ImGui::SliderFloat(T(TKEY("cirrus_altitude"), "Cirrus Altitude"), &cirrus.altitude, 1.f, 24000.f, "%.0f m");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("cirrus_altitude_hint"), "Height controls the cloud sheet and its atmospheric lighting. It does not extend the low-cloud ray march."));
	if (!SceneWidgetInterceptor::IsArmed()) {
		textures.EnsureLoaded("Data/Textures/PhysicalSky/cirrus.dds");
		if (!NdfManager::IsTextureNdf(textures.Query("Data/Textures/PhysicalSky/cirrus.dds"), 3))
			Util::Text::WrappedWarning("%s", T(TKEY("cirrus_patterns_missing"), "Cirrus requires a linear RGB cirrus.dds. If it is missing or incompatible, only cirrus is disabled."));
	}
	DrawLayerWeatherState<false>(cirrus.weather, textures);
	if (ImGui::TreeNode(T(TKEY("cloud_cirrus_phase"), "Cirrus Phase and Scattering"))) {
		ImGui::TextWrapped("%s", T(TKEY("cloud_cirrus_phase_desc"), "Cirrus uses an equally weighted, normalized dual-HG phase approximation. Positive G favors forward scattering; negative G favors backward scattering. These parameters affect only cirrus."));
		ImGui::SliderFloat(T(TKEY("cloud_phase_forward"), "Cirrus Forward Phase G"), &lighting.phaseForwardG, 0.f, 0.95f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_phase_forward_tooltip"), "Forward lobe of the cirrus phase. Higher values concentrate a brighter glow around the sun or moon when looking toward it."));
		ImGui::SliderFloat(T(TKEY("cloud_phase_backward"), "Cirrus Backward Phase G"), &lighting.phaseBackwardG, -0.95f, 0.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_phase_backward_tooltip"), "Backward lobe of the cirrus phase. More negative values brighten cirrus when looking away from the sun or moon."));
		ImGui::SliderFloat(T(TKEY("cloud_cirrus_light_thickness"), "Cirrus Lighting Thickness (m)"), &lighting.cirrusLightThickness, 1.f, 1000.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_cirrus_thickness_desc"), "Effective geometric thickness used to estimate the sunlight path through cirrus and its attenuation, especially at grazing angles."));
		ImGui::TreePop();
	}
	if (!SceneWidgetInterceptor::IsArmed() && ImGui::TreeNode(T(TKEY("cirrus_pattern_settings"), "Pattern Scale & Texture"))) {
		ImGui::SliderFloat(T(TKEY("cirrus_uv_size"), "Cirrus UV Size"), &cirrus.uvSize, 0.1f, 32.f, "%.2f x", ImGuiSliderFlags_Logarithmic);
		Util::HoverTip(T(TKEY("cirrus_uv_size_tooltip"), "Scales the cirrus weather and streak patterns together. Larger values give broader, less repetitive cirrus."));
		Util::Text::WrappedSecondary("%s", T(TKEY("cirrus_uv_size_hint"), "Larger values enlarge both weather and detail patterns without changing wind speed. At 1x, weather repeats every 16.384 km and details every 4.29 km. This is a global setting; scenes cannot override it."));
		ImGui::TextUnformatted("Data/Textures/PhysicalSky/cirrus.dds");  // i18n-ignore: file path
		ImGui::TreePop();
	}
}

void MidCloudMapManager::DrawSettings(MidCloudSettings& settings, NdfTextureManager& textures)
{
	ImGui::Checkbox(T(TKEY("middle_enabled"), "Enable middle clouds"), &settings.enabled);
	ImGui::SliderFloat(T(TKEY("middle_density"), "Middle cloud density"), &settings.densityScale, 0.f, 0.1f, "%.4f");
	Util::HoverTip(T(TKEY("cloud_layer_fade_hint"), "Set density to zero to hide this layer in a scene. Density blends smoothly between weathers; keep the layer enabled in the global settings."));
	ImGui::SliderFloat(T(TKEY("middle_altitude"), "Middle cloud base"), &settings.altitude, 100.f, 16000.f, "%.0f m");
	Util::HoverTip(T(TKEY("middle_altitude_tooltip"), "Altitude of the bottom of the middle-cloud layer above the worldspace ground level."));
	ImGui::SliderFloat(T(TKEY("middle_thickness"), "Middle cloud height range"), &settings.thickness, 100.f, 4000.f, "%.0f m");
	Util::HoverTip(T(TKEY("middle_thickness_tooltip"), "Maximum thickness of the layer above its base. Coverage decides how much of this range each cloud fills."));
	ImGui::SliderFloat(T(TKEY("middle_size"), "Weather Size"), &settings.uvSize, 0.1f, 8.f, "%.2f x");
	Util::HoverTip(T(TKEY("middle_size_tooltip"), "Scales the middle-cloud weather pattern. At 1x it repeats every 16.384 km; larger values spread cloud masses over more of the sky."));
	DrawLayerWeatherState<true>(settings.weather, textures);
	if (ImGui::TreeNode(T(TKEY("middle_shape_detail"), "Shape & Detail"))) {
		ImGui::SliderFloat(T(TKEY("middle_softness"), "Top and bottom softness"), &settings.edgeSoftness, 0.01f, 0.5f);
		Util::HoverTip(T(TKEY("middle_softness_tooltip"), "Fraction of the cloud's thickness over which density fades in at the base and out at the top. Higher values give hazier edges."));
		ImGui::SliderFloat(T(TKEY("middle_cell_frequency"), "Cloud cell frequency"), &settings.cellFrequency, 0.25f, 16.f);
		Util::HoverTip(T(TKEY("middle_cell_frequency_tooltip"), "Size of the cloudlets that break up the layer. Higher values give more, smaller cells."));
		ImGui::SliderFloat(T(TKEY("middle_ac_cells"), "Ac cloud cell strength"), &settings.cellStrength, 0.f, 1.f);
		Util::HoverTip(T(TKEY("middle_ac_cells_tooltip"), "How strongly altocumulus areas split into separate cloudlets. 0 keeps them as a continuous sheet."));
		ImGui::SliderFloat(T(TKEY("middle_as_cells"), "As cloud cell strength"), &settings.stratusCellStrength, 0.f, 1.f);
		Util::HoverTip(T(TKEY("middle_as_cells_tooltip"), "How strongly altostratus areas are broken up by cells. Low values keep the smooth, sheet-like look of altostratus."));
		ImGui::SliderFloat(T(TKEY("middle_warp"), "Cloud cell distortion"), &settings.warpStrength, 0.f, 0.5f);
		Util::HoverTip(T(TKEY("middle_warp_tooltip"), "Shifts whole cells with broad noise so the cloudlets lose their regular grid look."));
		const char* detailModes[] = { T(TKEY("middle_detail_2d"), "2D surface"), T(TKEY("middle_detail_3d"), "3D volume") };
		int detailMode = static_cast<int>(std::min(settings.detailMode, 1u));
		if (ImGui::Combo(T(TKEY("middle_detail_mode"), "Detail representation"), &detailMode, detailModes, IM_ARRAYSIZE(detailModes)))
			settings.detailMode = static_cast<uint32_t>(detailMode);
		Util::HoverTip(T(TKEY("middle_detail_mode_tooltip"), "3D volume shapes the whole cloud body with the shared detail noise. 2D surface uses one horizontal slice of the same noise, mainly for comparison."));
		ImGui::SliderFloat(T(TKEY("middle_detail_scale"), "Detail texture size"), &settings.detailScale, 200.f, 4000.f, "%.0f m");
		Util::HoverTip(T(TKEY("middle_detail_scale_tooltip"), "World size of one repeat of the detail noise on middle clouds. Larger values give bigger billows and wisps."));
		Util::Text::WrappedSecondary("%s", T(TKEY("middle_detail_hint"), "Final density uses the shared Billow and Wisp noises: As selects Wisp, Ac selects Billow. 3D shapes the volume; 2D uses a horizontal noise slice. Detail size is independent of Weather Size. Both modes follow the upper-cloud wind."));
		ImGui::SliderFloat(T(TKEY("middle_height_power"), "Coverage to thickness response"), &settings.heightPower, 0.25f, 4.f);
		Util::HoverTip(T(TKEY("middle_height_power_tooltip"), "Power applied to coverage before it sets cloud thickness. Above 1 only dense areas grow thick; below 1 thin coverage already fills much of the height range."));
		ImGui::TreePop();
	}
	if (ImGui::TreeNode("Bands", T(TKEY("middle_bands"), "Cloud bands"))) {  // i18n-ignore: ImGui ID
		ImGui::SliderFloat(T(TKEY("middle_band_direction"), "Band direction"), &settings.bands.direction, 0.f, 180.f, "%.0f deg");
		ImGui::SliderFloat(T(TKEY("middle_band_wavelength"), "Band spacing"), &settings.bands.wavelength, 500.f, 16000.f, "%.0f m");
		ImGui::SliderFloat(T(TKEY("middle_band_warp"), "Band bend (wavelengths)"), &settings.bands.warp, 0.f, 1.f);
		Util::HoverTip(T(TKEY("middle_band_warp_tooltip"), "How far the bands wander sideways, in band spacings, so they curve instead of running straight."));
		ImGui::SliderFloat(T(TKEY("middle_band_coverage"), "Band organization"), &settings.bands.coverage, 0.f, 1.f);
		Util::HoverTip(T(TKEY("middle_band_coverage_tooltip"), "How strongly the cloud gathers into bands with clear gaps between them. 0 leaves the layer unbanded."));
		ImGui::SliderFloat(T(TKEY("middle_band_thickness"), "Thickness contrast"), &settings.bands.thickness, 0.f, 1.f);
		Util::HoverTip(T(TKEY("middle_band_thickness_tooltip"), "Varies cloud thickness along the waves by moving the top relative to the bottom, so crests are thicker than troughs."));
		ImGui::SliderFloat(T(TKEY("middle_band_displacement"), "Layer undulation"), &settings.bands.displacement, 0.f, .5f);
		Util::HoverTip(T(TKEY("middle_band_displacement_tooltip"), "Moves the whole layer up and down along the waves, as a fraction of its thickness."));
		Util::Text::WrappedSecondary("%s", T(TKEY("middle_band_hint"), "Spacing is the nominal world distance between bands, independent of Weather Size. Local weather and cloud cells vary band width and allow breaks or merged regions. Bend smoothly shifts neighboring wavefronts in world space, measured in wavelengths. Billow and Wisp shape the final volume. Thickness contrast and layer undulation also work without coverage gaps; undulation is a fraction of layer thickness."));
		ImGui::TreePop();
	}
}

#undef I18N_KEY_PREFIX
