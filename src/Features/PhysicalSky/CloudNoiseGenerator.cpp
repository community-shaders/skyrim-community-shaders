#include "CloudNoiseGenerator.h"

#include "Features/PhysicalSky/CloudMaps.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Util.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <imgui.h>

namespace
{
	float FiniteClamp(float value, float low, float high, float fallback)
	{
		return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
	}

	CloudNoiseBand Sanitize(CloudNoiseBand band, uint32_t maximumFrequency)
	{
		band.frequency = std::clamp(band.frequency, 1u, maximumFrequency);
		band.octaves = std::clamp(band.octaves, 1u, 6u);
		band.persistence = FiniteClamp(band.persistence, 0.f, 1.f, 0.5f);
		band.exponent = FiniteClamp(band.exponent, 0.1f, 6.f, 1.f);
		band.contrast = FiniteClamp(band.contrast, 0.f, 6.f, 1.f);
		band.bias = FiniteClamp(band.bias, -1.f, 1.f, 0.f);
		band.perlinMix = FiniteClamp(band.perlinMix, 0.f, 1.f, 1.f);
		band.padding = 0.f;
		return band;
	}
}

void CloudNoiseGenerator::SetupResources()
{
	shape = nullptr;
	pendingShape = nullptr;
	adjustment = nullptr;
	pendingAdjustment = nullptr;
	generatedSource = nullptr;
	pendingSource = nullptr;
	valid = pending = false;
}

bool CloudNoiseGenerator::Update(const CloudNoiseSettings& settings, const CloudFile& source)
{
	if (!source || source->dimension != D3D11_SRV_DIMENSION_TEXTURE2D)
		return false;
	const auto width = source->width;
	const auto height = source->height;
	const auto mipCount = source->mips;
	Parameters data{};
	for (size_t i = 0; i < data.shape.size(); ++i)
		data.shape[i] = Sanitize(settings.shape[i], kShapeSize / 2u);
	for (size_t i = 0; i < data.warp.size(); ++i)
		data.warp[i] = Sanitize(settings.warp[i], std::max(std::min(width, height) / 2u, 1u));
	data.seed = settings.seed;
	data.warpCorrelation = FiniteClamp(settings.warpCorrelation, -1.f, 1.f, -0.35f);
	if (valid && generatedSource == source && std::memcmp(&data, &generated, sizeof(data)) == 0) {
		pending = false;
		return false;
	}
	if (!pending || pendingSource != source || std::memcmp(&data, &requested, sizeof(data)) != 0) {
		requested = data;
		pendingSource = source;
		nextSlice = 0;
		pending = true;
		if (!pendingShape) {
			D3D11_TEXTURE3D_DESC desc{};
			desc.Width = desc.Height = desc.Depth = kShapeSize;
			desc.MipLevels = 8;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			pendingShape = CloudMaps::MakeTexture3D(desc, "PhysicalSky::GeneratedCloudNoise");
		}
		if (!pendingAdjustment || pendingAdjustment->Desc().Width != width || pendingAdjustment->Desc().Height != height || pendingAdjustment->Desc().MipLevels != mipCount) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = width;
			desc.Height = height;
			desc.MipLevels = mipCount;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			pendingAdjustment = CloudMaps::MakeTexture2D(desc, "PhysicalSky::GeneratedCloudAdjustment");
		}
	}

	// Each slice must run, and a waiting one would be replaced. The clouds keep the old pair until the last one has run.
	if (!CloudMaps::Get().Idle(CloudMaps::Owner::Noise))
		return false;
	if (nextSlice == kShapeSize) {
		// The clouds read the old pair until their next registration is adopted, so the next tile gets maps of its own.
		shape = std::move(pendingShape);
		adjustment = std::move(pendingAdjustment);
		generated = requested;
		generatedSource = pendingSource;
		valid = true;
		pending = false;
		return true;
	}

	using Input = CloudMaps::Input;
	using Program = CloudMaps::Program;
	const bool lastSlice = nextSlice + kSlicesPerFrame == kShapeSize;
	std::vector<CloudMaps::Step> steps;
	// Inputs: SourceAdjustment, PreviousAdjustment, PreviousShape, ShapeOutput, AdjustmentOutput, Parameters.
	const auto add = [&](std::string a_name, Program a_program, std::vector<Input> a_inputs, std::array<uint32_t, 3> a_groups, bool a_due) {
		CloudMaps::Step step{ .name = std::move(a_name), .program = a_program, .inputs = std::move(a_inputs), .groups = a_groups, .due = a_due };
		step.Constants(data);
		steps.push_back(std::move(step));
	};
	data.firstSlice = nextSlice;
	add("noise.shape", Program::Shape,
		{ Input::Srv(nullptr), Input::Srv(nullptr), Input::Srv(nullptr), Input::Uav(pendingShape, 0), Input::Srv(nullptr), Input::Latch() },
		{ kShapeSize / 4u, kShapeSize / 4u, kSlicesPerFrame / 4u }, true);
	// The graph has no 3D GenerateMips.
	for (uint32_t mip = 1; mip < pendingShape->Desc().MipLevels; ++mip) {
		const uint32_t size = std::max(kShapeSize >> mip, 1u);
		add(std::format("noise.shape.mip{}", mip), Program::ShapeMip,
			{ Input::Srv(nullptr), Input::Srv(nullptr), Input::SrvMip(pendingShape, mip - 1u), Input::Uav(pendingShape, mip), Input::Srv(nullptr), Input::Latch() },
			{ (size + 3u) / 4u, (size + 3u) / 4u, (size + 3u) / 4u }, lastSlice);
	}
	add("noise.adjustment", Program::Adjustment,
		{ Input::Srv(source), Input::Srv(nullptr), Input::Srv(nullptr), Input::Srv(nullptr), Input::Uav(pendingAdjustment, 0), Input::Latch() },
		{ (width + 7u) / 8u, (height + 7u) / 8u, 1 }, lastSlice);
	for (uint32_t mip = 1; mip < mipCount; ++mip) {
		data.mip = mip;
		add(std::format("noise.adjustment.mip{}", mip), Program::AdjustmentMip,
			{ Input::Srv(source), Input::SrvMip(pendingAdjustment, mip - 1u), Input::Srv(nullptr), Input::Srv(nullptr), Input::Uav(pendingAdjustment, mip), Input::Latch() },
			{ (std::max(width >> mip, 1u) + 7u) / 8u, (std::max(height >> mip, 1u) + 7u) / 8u, 1 }, lastSlice);
	}
	CloudMaps::Get().Submit(CloudMaps::Owner::Noise, std::move(steps));
	nextSlice += kSlicesPerFrame;
	return false;
}

#define I18N_KEY_PREFIX "feature.physical_sky."

void CloudNoiseGenerator::DrawSettings(CloudNoiseSettings& settings)
{
	if (!ImGui::TreeNode(T(TKEY("cloud_noise_inputs"), "Cloud Noise Inputs")))
		return;
	ImGui::Checkbox(T(TKEY("procedural_cloud_noise"), "Procedural Noise"), &settings.procedural);
	Util::HoverTip(T(TKEY("procedural_cloud_noise_tooltip"), "Generates the cloud shape noise on the GPU from the settings below instead of loading it from DDS textures."));
	if (settings.procedural) {
		if (ImGui::Button(T(TKEY("reset_cloud_noise"), "Reset Noise Defaults")))
			settings = {};
		ImGui::InputScalar(T(TKEY("cloud_noise_seed"), "Noise Seed"), ImGuiDataType_U32, &settings.seed);
		const char* labels[] = {
			T(TKEY("cloud_noise_billows"), "R: Perlin-Worley Billows"),
			T(TKEY("cloud_noise_coarse_wisps"), "G: Coarse Wisps"),
			T(TKEY("cloud_noise_near_wisps"), "B: Near Wisps"),
			T(TKEY("cloud_noise_fine_erosion"), "A: Fine Erosion"),
			T(TKEY("cloud_noise_warp_x"), "G: Warp X"),
			T(TKEY("cloud_noise_warp_y"), "B: Warp Y")
		};
		for (uint32_t i = 0; i < 6; ++i) {
			ImGui::PushID(i);
			if (ImGui::TreeNode(labels[i])) {
				auto& band = i < 4 ? settings.shape[i] : settings.warp[i - 4];
				const uint32_t one = 1, maxFrequency = i < 4 ? 64 : 32, maxOctaves = 6;
				ImGui::SliderScalar(T(TKEY("cloud_noise_frequency"), "Cells Per Tile"), ImGuiDataType_U32, &band.frequency, &one, &maxFrequency);
				Util::HoverTip(T(TKEY("cloud_noise_frequency_tooltip"), "Number of noise cells across one tile of the generated texture. Higher values give smaller features."));
				ImGui::SliderScalar(T(TKEY("cloud_noise_octaves"), "Octaves"), ImGuiDataType_U32, &band.octaves, &one, &maxOctaves);
				Util::HoverTip(T(TKEY("cloud_noise_octaves_tooltip"), "Number of progressively finer noise layers summed together."));
				ImGui::SliderFloat(T(TKEY("cloud_noise_persistence"), "Detail Weight"), &band.persistence, 0.f, 1.f);
				Util::HoverTip(T(TKEY("cloud_noise_persistence_tooltip"), "Weight of each finer octave relative to the previous one. Higher values keep more small-scale detail."));
				ImGui::SliderFloat(T(TKEY("cloud_noise_response"), "Response Exponent"), &band.exponent, 0.1f, 6.f);
				Util::HoverTip(T(TKEY("cloud_noise_response_tooltip"), "Power applied to the noise. Above 1 darkens its low values; below 1 brightens them."));
				ImGui::SliderFloat(T(TKEY("cloud_noise_contrast"), "Contrast"), &band.contrast, 0.f, 6.f);
				Util::HoverTip(T(TKEY("cloud_noise_contrast_tooltip"), "Stretches the noise around its midpoint. Higher values push more of it toward black or white."));
				ImGui::SliderFloat(T(TKEY("cloud_noise_bias"), "Bias"), &band.bias, -1.f, 1.f);
				Util::HoverTip(T(TKEY("cloud_noise_bias_tooltip"), "Value added to the noise, shifting the whole channel brighter or darker."));
				if (i == 0) {
					ImGui::SliderFloat(T(TKEY("cloud_noise_perlin_mix"), "Perlin Blend"), &band.perlinMix, 0.f, 1.f);
					Util::HoverTip(T(TKEY("cloud_noise_perlin_mix_tooltip"), "Blends Perlin noise into the Worley billows, filling the gaps between round cells where the Perlin noise is high."));
				}
				if (i > 0 && i < 4)
					ImGui::TextUnformatted(T(TKEY("cloud_noise_alligator"), "Alligator Noise"));
				ImGui::TreePop();
			}
			ImGui::PopID();
		}
		ImGui::SliderFloat(T(TKEY("cloud_noise_warp_correlation"), "Warp Correlation"), &settings.warpCorrelation, -1.f, 1.f);
		Util::HoverTip(T(TKEY("cloud_noise_warp_correlation_tooltip"), "Correlation between the X and Y warp noises. 0 warps the axes independently; 1 moves them together and -1 in opposite directions."));
		if (pending)
			ImGui::ProgressBar(static_cast<float>(nextSlice) / kShapeSize, { -1, 0 }, T(TKEY("cloud_noise_generating"), "Generating noise"));
		ImGui::TextWrapped("%s", T(TKEY("cloud_noise_generation_hint"), "Edits generate a new tile over several frames. The complete tile and its mip chain replace the previous noise together."));
		ImGui::TextWrapped("%s", T(TKEY("cloud_noise_bandwidth_hint"), "Higher Cells Per Tile produces smaller features. Octaves finer than the texture can resolve are omitted. Vertical height profiles remain unchanged."));
	} else
		ImGui::TextWrapped("%s", T(TKEY("cloud_noise_dds_hint"), "Uses DDS inputs. Missing shape noise uses procedural noise. Both Nubis LUTs are required. Reload Cloud Textures after replacing files."));
	ImGui::TreePop();
}

#undef I18N_KEY_PREFIX
