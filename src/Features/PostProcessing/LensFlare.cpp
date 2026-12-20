#include "LensFlare.h"
#include "Snapshot/EngineReads.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/PostProcessing.h"
#include "I18n/I18n.h"
#include "Menu/MenuIcons.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugView.h"

namespace
{
	uint GetFFTVariant(uint resolution)
	{
		return static_cast<uint>(std::countr_zero(resolution) - std::countr_zero(LensFlare::FFT_MIN));
	}
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LensFlare::Settings,
	Intensity,
	ThresholdEV,
	ThresholdRange,
	GhostStrength,
	GhostChromaShift,
	GhostModeInt,
	FFTResolution,
	KernelScale,
	FStop,
	ApertureBlades,
	ApertureRotation,
	HaloStrength,
	HaloRadius,
	HaloWidth,
	HaloCompression,
	HaloChromaShift,
	Tint,
	GLocalMask,
	Ghosts)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LensFlare::GhostSettings,
	Color,
	Scale,
	Enabled,
	KernelScale)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LensFlare::DebugSettings,
	blurIterations,
	disableThreshold,
	disableGhosts,
	disableBlur)

uint LensFlare::NormaliseFFTResolution(int a_resolution)
{
	const uint clamped = std::clamp(static_cast<uint>(std::max(a_resolution, 0)), FFT_MIN, FFT_MAX);
	return std::bit_ceil(clamped);
}

LensFlare::LensFlareCB LensFlare::BuildConstants(uint a_width, uint a_height) const
{
	LensFlareCB data = {};
	data.ThresholdLevel = std::exp2f(settings.ThresholdEV - 3.0f);  // EV100 → linear luminance
	data.ThresholdRange = settings.ThresholdRange;
	data.DisableThreshold = debugsettings.disableThreshold;
	data.GhostStrength = settings.GhostStrength;
	data.GhostChromaShift = settings.GhostChromaShift;
	data.HaloStrength = settings.HaloStrength;
	data.HaloRadius = settings.HaloRadius;
	data.HaloWidth = settings.HaloWidth;
	data.HaloCompression = settings.HaloCompression;
	data.HaloChromaShift = settings.HaloChromaShift;
	data.Intensity = settings.Intensity;
	data.FFTResolution = NormaliseFFTResolution(settings.FFTResolution);
	std::memcpy(data.Tint, settings.Tint.data(), sizeof(float) * 3);
	data.GLocalMask = settings.GLocalMask ? 1 : 0;

	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	const float fStop = cam ? cam->FNumber : settings.FStop;
	const int apertureBlades = cam ? cam->ApertureBladeCount : settings.ApertureBlades;
	const float apertureRotationDeg = cam ? cam->ApertureBladeRotationDeg : settings.ApertureRotation;

	uint enabledMask = 0;
	for (int i = 0; i < NUM_GHOSTS; i++) {
		std::memcpy(&data.GhostColors[i * 4], settings.Ghosts[i].Color.data(), sizeof(float) * 4);
		data.GhostScalesPacked[i] = settings.Ghosts[i].Scale;
		// Effective kernel scale = global * per-ghost multiplier
		data.GhostKernelScalesPacked[i] = settings.KernelScale * settings.Ghosts[i].KernelScale;
		if (settings.Ghosts[i].Enabled)
			enabledMask |= (1u << i);
	}
	data.ActiveGhostMask = enabledMask;
	data.KernelScale = settings.KernelScale;
	data.AspectRatio = (float)a_width / (float)a_height;
	data.ApertureBlades = apertureBlades;
	data.ApertureRotation = apertureRotationDeg * 3.14159265358979323846f / 180.0f;  // degrees → radians
	data.ApertureSize = 1.0f / std::max(fStop, 1.0f);

	// Compute PadScale based on mode
	GhostMode mode = static_cast<GhostMode>(settings.GhostModeInt.Get());
	float maxKernelScale = settings.KernelScale;  // Quality mode: use global directly
	if (mode == GhostMode::Ultra) {
		// Ultra: PadScale based on max effective scale across enabled ghosts
		maxKernelScale = 0.0f;
		for (int i = 0; i < NUM_GHOSTS; i++) {
			if (settings.Ghosts[i].Enabled)
				maxKernelScale = std::max(maxKernelScale, settings.KernelScale * settings.Ghosts[i].KernelScale);
		}
		if (maxKernelScale == 0.0f)
			maxKernelScale = settings.KernelScale;  // fallback if none enabled
	}
	data.PadScale = std::clamp(1.0f - maxKernelScale, 0.1f, 1.0f);
	return data;
}

std::vector<LensFlare::KernelGroup> LensFlare::KernelGroups(uint32_t a_activeGhostMask) const
{
	std::vector<KernelGroup> groups;

	if (static_cast<GhostMode>(settings.GhostModeInt.Get()) == GhostMode::Ultra) {
		// Group enabled ghosts by effective kernel scale (merge similar within 0.001)
		for (int i = 0; i < NUM_GHOSTS; i++) {
			if (!(a_activeGhostMask & (1u << i)))
				continue;
			float ks = settings.KernelScale * settings.Ghosts[i].KernelScale;  // effective scale
			bool merged = false;
			for (auto& g : groups) {
				if (std::abs(g.kernelScale - ks) < 0.001f) {
					g.ghostMask |= (1u << i);
					merged = true;
					break;
				}
			}
			if (!merged) {
				if ((int)groups.size() < MAX_KERNEL_GROUPS) {
					groups.push_back({ ks, 1u << (uint)i });
				} else {
					// Overflow: merge into closest existing group
					float bestDist = 1e9f;
					int bestIdx = 0;
					for (int g = 0; g < (int)groups.size(); g++) {
						float d = std::abs(groups[g].kernelScale - ks);
						if (d < bestDist) {
							bestDist = d;
							bestIdx = g;
						}
					}
					groups[bestIdx].ghostMask |= (1u << i);
				}
			}
		}
	}

	if (groups.empty()) {
		// Quality mode or no Ultra groups: single pass with global KernelScale
		groups.push_back({ settings.KernelScale, a_activeGhostMask });
	}
	return groups;
}

LensFlare::LensFlare()
{
	settings.FFTResolution.Bind(CS::SettingRegistry::Declare("PostProcessing.LensFlare.FFTResolution"));
	settings.GhostModeInt.Bind(CS::SettingRegistry::Declare("PostProcessing.LensFlare.GhostModeInt"));
}

void LensFlare::DrawSettings()
{
	auto tooltip = [](const char* text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(text);
	};

	ImGui::SliderFloat(T("feature.post_processing.lens_flare.intensity", "Intensity"), &settings.Intensity, 0.0f, 1.0f, "%.3f");
	tooltip(T("feature.post_processing.lens_flare.tooltip_intensity", "Master intensity for the entire lens flare effect"));
	ImGui::ColorEdit3(T("feature.post_processing.lens_flare.tint", "Tint"), settings.Tint.data());
	tooltip(T("feature.post_processing.lens_flare.tooltip_tint", "Radial color gradient applied to the flare effect"));

	// Threshold
	ImGui::SeparatorText(T("feature.post_processing.lens_flare.threshold", "Threshold"));
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.threshold_ev", "Threshold (Neutral EV100)"), &settings.ThresholdEV, -7.0f, 23.0f, "%+.2f EV100");
	tooltip(T("feature.post_processing.lens_flare.threshold_ev_hint", "Threshold on the RGB average before exposure. EV100 denotes equivalent neutral luminance on the Physical Sky / Linear Lighting scale: 0 EV100 = approximately RGB 0.125 = 0.125 cd/m2 for neutral gray (K = 12.5). Colored pixels are not thresholded by luminance."));
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.threshold_range", "Threshold Range"), &settings.ThresholdRange, 0.01f, 5.0f, "%.3f");
	tooltip(T("feature.post_processing.lens_flare.tooltip_threshold_range", "Fade range for the threshold cutoff"));

	// Ghost Settings
	ImGui::SeparatorText(T("feature.post_processing.lens_flare.ghost_settings", "Ghost Settings"));

	{
		const char* modeNames[] = {
			T("feature.post_processing.lens_flare.ghost_mode_fast", "Fast (Procedural)"),
			T("feature.post_processing.lens_flare.ghost_mode_quality", "Quality (FFT Bokeh)"),
			T("feature.post_processing.lens_flare.ghost_mode_ultra", "Ultra (Per-Ghost FFT)")
		};
		Util::Combo(T("feature.post_processing.lens_flare.ghost_mode", "Ghost Mode"), settings.GhostModeInt, modeNames, 3);
		tooltip(T("feature.post_processing.lens_flare.tooltip_ghost_mode",
			"Fast: procedural radial ghosts (low cost).\n"
			"Quality: FFT convolution with bokeh shape.\n"
			"Ultra: per-ghost kernel sizes via multi-pass FFT (expensive)."));
	}

	if (settings.GhostModeInt == static_cast<int>(GhostMode::Quality) || settings.GhostModeInt == static_cast<int>(GhostMode::Ultra)) {
		// Procedural aperture settings. The Cinematic Camera owns the physical
		// aperture while active; show the effective values read-only.
		const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;

		int apertureBlades = settings.ApertureBlades;
		if (cam)
			apertureBlades = cam->ApertureBladeCount;
		float fStop = settings.FStop;
		if (cam)
			fStop = cam->FNumber;
		float apertureRotation = settings.ApertureRotation;
		if (cam)
			apertureRotation = cam->ApertureBladeRotationDeg;

		if (cam)
			DrawCameraControlledNote();
		ImGui::BeginDisabled(cam != nullptr);
		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.ApertureBlades, 1.0f);
			ImGui::SliderInt(T("feature.post_processing.lens_flare.aperture_blades", "Aperture Blades"), &apertureBlades, 3, 10);
		}
		tooltip(T("feature.post_processing.lens_flare.tooltip_aperture_blades", "Number of aperture blades for the procedural bokeh shape."));

		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.FStop, 1.0f);
			ImGui::SliderFloat(T("feature.post_processing.lens_flare.f_stop", "F-Stop"), &fStop, 1.0f, 22.0f, "F%.1f");
		}
		tooltip(T("feature.post_processing.lens_flare.tooltip_f_stop",
			"Aperture f-number (e.g. F2.8). Smaller = larger aperture.\n"
			"Controls the bokeh shape characteristics."));

		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.ApertureRotation, 1.0f);
			ImGui::SliderFloat(T("feature.post_processing.lens_flare.aperture_rotation", "Aperture Rotation"), &apertureRotation, -180.0f, 180.0f, "%.1f deg");
		}
		tooltip(T("feature.post_processing.lens_flare.tooltip_aperture_rotation", "Rotation of the procedural aperture."));
		ImGui::EndDisabled();

		if (!cam && !SceneWidgetInterceptor::IsArmed()) {
			settings.ApertureBlades = apertureBlades;
			settings.FStop = fStop;
			settings.ApertureRotation = apertureRotation;
		}

		// FFT Resolution
		{
			const char* resNames[] = { "128", "256", "512", "1024" };
			int resValues[] = { 128, 256, 512, 1024 };
			int curIdx = 1;
			for (int i = 0; i < 4; i++)
				if (resValues[i] == settings.FFTResolution)
					curIdx = i;

			ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
			if (ImGui::Combo(T("feature.post_processing.lens_flare.fft_resolution", "FFT Resolution"), &curIdx, resNames, 4))
				settings.FFTResolution = resValues[curIdx];
			ImGui::EndDisabled();

			tooltip(T("feature.post_processing.lens_flare.tooltip_fft_resolution", "Resolution of the FFT convolution. Higher = sharper bokeh ghost shapes but more expensive."));
		}

		ImGui::SliderFloat(T("feature.post_processing.lens_flare.kernel_scale", "Kernel Scale"), &settings.KernelScale, 0.01f, 0.5f, "%.3f");
		tooltip(T("feature.post_processing.lens_flare.tooltip_kernel_scale",
			"Base size of the bokeh kernel relative to FFT resolution.\n"
			"Per-ghost scales multiply this value in Ultra mode."));
	}

	ImGui::SliderFloat(T("feature.post_processing.lens_flare.ghost_strength", "Ghost Strength"), &settings.GhostStrength, 0.0f, 1.0f, "%.3f");
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.ghost_chroma_shift", "Ghost Chroma Shift"), &settings.GhostChromaShift, 0.0f, 0.1f, "%.4f");
	ImGui::Checkbox(T("feature.post_processing.lens_flare.non_intrusive_ghosts", "Non-intrusive Ghosts"), &settings.GLocalMask);
	tooltip(T("feature.post_processing.lens_flare.tooltip_non_intrusive_ghosts", "Only apply ghost flaring when looking directly at light sources"));

	if (ImGui::TreeNode(T("feature.post_processing.lens_flare.custom_ghost_colors_scales", "Custom Ghost Colors & Scales"))) {
		for (int i = 0; i < NUM_GHOSTS; i++) {
			ImGui::PushID(i);
			char label[32];
			snprintf(label, sizeof(label), T("feature.post_processing.lens_flare.ghost", "Ghost %d"), i + 1);
			if (ImGui::TreeNode(label)) {
				ImGui::Checkbox(T("feature.post_processing.lens_flare.enabled", "Enabled"), &settings.Ghosts[i].Enabled);
				ImGui::ColorEdit4(T("feature.post_processing.lens_flare.color", "Color"), settings.Ghosts[i].Color.data());
				ImGui::SliderFloat(T("feature.post_processing.lens_flare.scale", "Scale"), &settings.Ghosts[i].Scale, -15.0f, 15.0f, "%.2f");
				if (settings.GhostModeInt == static_cast<int>(GhostMode::Ultra)) {
					ImGui::SliderFloat(T("feature.post_processing.lens_flare.kernel_scale_2", "Kernel Scale"), &settings.Ghosts[i].KernelScale, 0.1f, 4.0f, "%.2fx");
					tooltip(T("feature.post_processing.lens_flare.tooltip_ghost_kernel_scale",
						"Multiplier on global Kernel Scale.\n"
						"1x = same as global, <1 = sharper, >1 = softer.\n"
						"Each distinct value requires a separate FFT pass."));
				}
				ImGui::TreePop();
			}
			ImGui::PopID();
		}
		ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
		if (Util::Button(T("feature.post_processing.lens_flare.reset_ghosts_to_default", "Reset Ghosts to Default"))) {
			GhostSettings defaults[NUM_GHOSTS] = {
				{ { { 1.0f, 0.8f, 0.4f, 1.0f } }, -1.5f, true, 1.0f },
				{ { { 1.0f, 1.0f, 0.6f, 1.0f } }, 2.5f, true, 1.0f },
				{ { { 0.8f, 0.8f, 1.0f, 1.0f } }, -5.0f, true, 1.0f },
				{ { { 0.5f, 1.0f, 0.4f, 1.0f } }, 10.0f, true, 1.0f },
				{ { { 0.5f, 0.8f, 1.0f, 1.0f } }, 0.7f, true, 1.0f },
				{ { { 0.9f, 1.0f, 0.8f, 1.0f } }, -0.4f, true, 1.0f },
				{ { { 1.0f, 0.8f, 0.4f, 1.0f } }, -0.2f, true, 1.0f },
				{ { { 0.9f, 0.7f, 0.7f, 1.0f } }, -0.1f, true, 1.0f },
			};
			std::memcpy(settings.Ghosts.data(), defaults, sizeof(settings.Ghosts));
		}
		ImGui::EndDisabled();
		ImGui::TreePop();
	}

	// Halo Settings
	ImGui::SeparatorText(T("feature.post_processing.lens_flare.halo_settings", "Halo Settings"));
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_strength", "Halo Strength"), &settings.HaloStrength, 0.0f, 1.0f, "%.3f");
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_radius", "Halo Radius"), &settings.HaloRadius, 0.0f, 1.0f, "%.3f");
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_width", "Halo Width"), &settings.HaloWidth, 0.0f, 1.0f, "%.3f");
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_compression", "Halo Compression"), &settings.HaloCompression, 0.1f, 2.0f, "%.3f");
	tooltip(T("feature.post_processing.lens_flare.tooltip_halo_compression", "Fisheye distortion strength for the halo effect"));
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_chroma_shift", "Halo Chroma Shift"), &settings.HaloChromaShift, 0.0f, 0.1f, "%.4f");
}

void LensFlare::DrawDebugSection()
{
	auto tooltip = [](const char* text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(text);
	};

	{
		Util::SectionCard card("##LensFlareOverrides", ICON_TI_ADJUSTMENTS_HORIZONTAL, T("feature.post_processing.lens_flare.debug_card_overrides", "Stage Overrides"));
		ImGui::Checkbox(T("feature.post_processing.lens_flare.disable_threshold", "Disable Threshold"), &debugsettings.disableThreshold);
		ImGui::Checkbox(T("feature.post_processing.lens_flare.disable_ghosts", "Disable Ghosts"), &debugsettings.disableGhosts);
		ImGui::Checkbox(T("feature.post_processing.lens_flare.disable_blur", "Disable Blur"), &debugsettings.disableBlur);
		ImGui::SliderInt(T("feature.post_processing.lens_flare.blur_iterations", "Blur Iterations"), &debugsettings.blurIterations, 1, 4);
		tooltip(T("feature.post_processing.lens_flare.tooltip_blur_iterations", "Kawase blur cycles (down+up). 1 = sharp, 2+ = smoother"));
	}

	Util::SectionCard card("##LensFlareBuffers", ICON_TI_EYE, T("feature.post_processing.lens_flare.debug_card_buffers", "Buffers"));
	static float debugRescale = .25f;
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.view_resize", "View Resize"), &debugRescale, 0.f, 1.f);
	BUFFER_VIEWER_NODE_TITLE(texThreshold, T("feature.post_processing.lens_flare.buffer_threshold", "Threshold (half-res)"), debugRescale);
	BUFFER_VIEWER_NODE_TITLE(texGhostHalo, T("feature.post_processing.lens_flare.buffer_ghost_halo", "Ghost + Halo (half-res)"), debugRescale);
	BUFFER_VIEWER_NODE_TITLE(texBlurTemp, T("feature.post_processing.lens_flare.buffer_blur_temp", "Blur Temp (quarter-res)"), debugRescale);
	if (settings.GhostModeInt >= (int)GhostMode::Quality) {
		BUFFER_VIEWER_NODE_TITLE(texFFTResult, T("feature.post_processing.lens_flare.buffer_fft_result", "FFT Convolution Result"), debugRescale);
	}
}

void LensFlare::RestoreDefaultSettings()
{
	settings = {};
}

void LensFlare::LoadSettings(json& o_json)
{
	settings = o_json;
}

void LensFlare::SaveSettings(json& o_json)
{
	o_json = settings;
}

void LensFlare::SetupResources()
{
	auto device = globals::d3d::device;

	logger::debug("LensFlare: Creating buffers...");
	{
		lensFlareCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<LensFlareCB>());
	}

	logger::debug("LensFlare: Creating samplers...");
	{
		D3D11_SAMPLER_DESC samplerDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, colorSampler.put()));

		D3D11_SAMPLER_DESC borderDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_BORDER,
			.AddressV = D3D11_TEXTURE_ADDRESS_BORDER,
			.AddressW = D3D11_TEXTURE_ADDRESS_BORDER,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&borderDesc, borderSampler.put()));
	}

	CompileComputeShaders();
	currentFFTResolution = NormaliseFFTResolution(settings.FFTResolution);
}

bool LensFlare::EnsureTextures()
{
	if (texThreshold)
		return true;
	const uint32_t frame = globals::state->frameCount;
	if (frame - textureFailFrame < kTextureRetryFrames)
		return false;

	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	try {
		auto gameTexMainCopy = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN_COPY];

		D3D11_TEXTURE2D_DESC baseDesc;
		REX::W32::AsReal(gameTexMainCopy.texture)->GetDesc(&baseDesc);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		auto createTex = [&](eastl::unique_ptr<Texture2D>& tex, uint width, uint height) {
			D3D11_TEXTURE2D_DESC texDesc = baseDesc;
			texDesc.Width = width;
			texDesc.Height = height;
			texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			texDesc.MipLevels = 1;
			texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			texDesc.MiscFlags = 0;
			tex = eastl::make_unique<Texture2D>(texDesc);
			tex->CreateSRV(srvDesc);
			tex->CreateUAV(uavDesc);
		};

		uint fullW = baseDesc.Width;
		uint fullH = baseDesc.Height;
		uint halfW = std::max(fullW / 2, 1u);
		uint halfH = std::max(fullH / 2, 1u);
		uint quarterW = std::max(fullW / 4, 1u);
		uint quarterH = std::max(fullH / 4, 1u);

		createTex(texThreshold, halfW, halfH);       // half resolution
		createTex(texGhostHalo, halfW, halfH);       // half resolution
		createTex(texBlurTemp, quarterW, quarterH);  // quarter resolution

		logger::debug("LensFlare: textures created - full {}x{}, half {}x{}, quarter {}x{}", fullW, fullH, halfW, halfH, quarterW, quarterH);
	} catch (const std::exception& e) {
		logger::error("[PostProcessing] Could not create Lens Flare textures: {}", e.what());
		ReleaseTextures();
		textureFailFrame = frame;
		return false;
	}
	return true;
}

void LensFlare::ReleaseTextures()
{
	outputReady = false;
	for (auto* texture : { &texThreshold, &texGhostHalo, &texBlurTemp, &texFFT[0], &texFFT[1], &texSceneFFT, &texFFTResult })
		texture->reset();
	for (auto& cache : bokehFFTCache) {
		cache.texture.reset();
		cache.valid = false;
	}
	bokehFFTDirty = true;
}

void LensFlare::ReleaseIdleResources()
{
	if (texThreshold && ++idleFrames > kIdleReleaseFrames)
		ReleaseTextures();
}

void LensFlare::CreateFFTTextures(uint resolution)
{
	currentFFTResolution = resolution;
	bokehFFTDirty = true;

	D3D11_TEXTURE2D_DESC texDesc = {
		.Width = resolution,
		.Height = resolution,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_R32G32_FLOAT,
		.SampleDesc = { .Count = 1, .Quality = 0 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = texDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
	};

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = texDesc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MipSlice = 0 }
	};

	// FFT ping-pong textures (RG32F)
	for (int pp = 0; pp < 2; pp++) {
		texFFT[pp] = eastl::make_unique<Texture2D>(texDesc);
		texFFT[pp]->CreateSRV(srvDesc);
		texFFT[pp]->CreateUAV(uavDesc);
	}

	for (auto& cache : bokehFFTCache) {
		cache.texture.reset();
		cache.valid = false;
	}

	// Scene FFT cache (RG32F) — reused across kernel groups in Ultra mode
	texSceneFFT = eastl::make_unique<Texture2D>(texDesc);
	texSceneFFT->CreateSRV(srvDesc);
	texSceneFFT->CreateUAV(uavDesc);

	// FFT result (RGBA16F at FFT resolution)
	texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	srvDesc.Format = texDesc.Format;
	uavDesc.Format = texDesc.Format;

	texFFTResult = eastl::make_unique<Texture2D>(texDesc);
	texFFTResult->CreateSRV(srvDesc);
	texFFTResult->CreateUAV(uavDesc);

	auto context = globals::d3d::context;
	const FLOAT clearColor[4] = { 0.f, 0.f, 0.f, 0.f };
	context->ClearUnorderedAccessViewFloat(texFFTResult->uav.get(), clearColor);

	logger::debug("LensFlare: FFT textures created at {}x{}", resolution, resolution);
}

void LensFlare::ClearShaderCache()
{
	outputReady = false;
	BumpShaderGeneration();
	const auto shaderPtrs = std::array{
		&thresholdCS, &ghostHaloCS, &blurDownCS, &blurUpCS,
		&fftMultiplyCS,
		&bokehPrepareCS, &fftThresholdCS, &fftGhostComposeCS, &fftGhostComposeFirstCS
	};

	{
		std::lock_guard lock(shaderMutex);
		for (auto shader : shaderPtrs)
			if ((*shader)) {
				(*shader)->Release();
				shader->detach();
			}
		for (auto shaders : { &fftRowCS, &fftColCS, &fftRowInvCS, &fftColInvCS }) {
			for (auto& shader : *shaders) {
				if (shader) {
					shader->Release();
					shader.detach();
				}
			}
		}
	}
	bokehFFTDirty = true;

	globals::shaderCache->ReloadShaderSources();
	CompileComputeShaders();
}

void LensFlare::CompileComputeShaders()
{
	std::vector<ComputeShaderCompileInfo> shaderInfos = {
		{ &thresholdCS, "lensflare.cs.hlsl", {}, "CSThreshold" },
		{ &ghostHaloCS, "lensflare.cs.hlsl", {}, "CSGhostHalo" },
		{ &blurDownCS, "lensflare.cs.hlsl", {}, "CSFlareDown" },
		{ &blurUpCS, "lensflare.cs.hlsl", {}, "CSFlareUp" },
		// FFT ghost pipeline shaders
		{ &bokehPrepareCS, "lensflare_fft.cs.hlsl", {}, "CSBokehPrepare" },
		{ &fftThresholdCS, "lensflare_fft.cs.hlsl", {}, "CSFFTThreshold" },
		{ &fftGhostComposeCS, "lensflare_fft.cs.hlsl", {}, "CSFFTGhostCompose" },
		{ &fftGhostComposeFirstCS, "lensflare_fft.cs.hlsl", { { "FIRST_GROUP", "" } }, "CSFFTGhostCompose" },
		{ &fftMultiplyCS, "lensflare_fft.cs.hlsl", {}, "CS_Multiply" },
	};

	static constexpr std::array<const char*, FFT_VARIANT_COUNT> fftSizes = { "128", "256", "512", "1024" };
	for (uint i = 0; i < FFT_VARIANT_COUNT; ++i) {
		shaderInfos.push_back({ &fftRowCS[i], "lensflare_fft.cs.hlsl", { { "ROW_PASS", "" }, { "FORWARD", "" }, { "FFT_SIZE", fftSizes[i] } }, "CS_FFT" });
		shaderInfos.push_back({ &fftColCS[i], "lensflare_fft.cs.hlsl", { { "COL_PASS", "" }, { "FORWARD", "" }, { "FFT_SIZE", fftSizes[i] } }, "CS_FFT" });
		shaderInfos.push_back({ &fftRowInvCS[i], "lensflare_fft.cs.hlsl", { { "ROW_PASS", "" }, { "INVERSE", "" }, { "FFT_SIZE", fftSizes[i] } }, "CS_FFT" });
		shaderInfos.push_back({ &fftColInvCS[i], "lensflare_fft.cs.hlsl", { { "COL_PASS", "" }, { "INVERSE", "" }, { "FFT_SIZE", fftSizes[i] } }, "CS_FFT" });
	}

	CompileComputeShadersAsync(L"Data\\Shaders\\PostProcessing\\LensFlare", shaderInfos);
}

bool LensFlare::FFTShadersReady(uint resolution) const
{
	const uint variant = GetFFTVariant(resolution);
	return AllShadersReady({ &fftRowCS[variant], &fftColCS[variant], &fftRowInvCS[variant], &fftColInvCS[variant],
		&bokehPrepareCS, &fftMultiplyCS, &fftThresholdCS, &fftGhostComposeCS, &fftGhostComposeFirstCS });
}

void LensFlare::DispatchFFT(ID3D11ComputeShader* shader, Texture2D* input, Texture2D* output, uint resolution)
{
	auto context = globals::d3d::context;

	ID3D11ShaderResourceView* srv = input->srv.get();
	ID3D11UnorderedAccessView* uav = output->uav.get();

	context->CSSetShaderResources(0, 1, &srv);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(shader, nullptr, 0);
	context->Dispatch(resolution, 1, 1);

	srv = nullptr;
	uav = nullptr;
	context->CSSetShaderResources(0, 1, &srv);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
}

void LensFlare::PrepareBokehFFT(BokehFFTCache& cache, const LensFlareCB& data)
{
	if (cache.valid && cache.kernelScale == data.KernelScale &&
		cache.apertureSize == data.ApertureSize && cache.apertureRotation == data.ApertureRotation &&
		cache.apertureBlades == data.ApertureBlades)
		return;

	if (!cache.texture) {
		cache.texture = eastl::make_unique<Texture2D>(texSceneFFT->desc);
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texSceneFFT->desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texSceneFFT->desc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};
		cache.texture->CreateSRV(srvDesc);
		cache.texture->CreateUAV(uavDesc);
	}

	auto context = globals::d3d::context;
	lensFlareCB->Update(data);
	auto cb = lensFlareCB->CB();
	context->CSSetConstantBuffers(1, 1, &cb);
	const uint fftVariant = GetFFTVariant(currentFFTResolution);

	// Step 1: Generate procedural aperture kernel → RG32F (real=aperture, imag=0), centered + zero-padded
	{
		std::array<ID3D11UnorderedAccessView*, 1> uavs = { texFFT[0]->uav.get() };

		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);

		context->CSSetShader(bokehPrepareCS.get(), nullptr, 0);
		context->Dispatch((currentFFTResolution + 7) >> 3, (currentFFTResolution + 7) >> 3, 1);

		uavs.fill(nullptr);
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	}

	// Step 2: Forward FFT bokeh kernel: texFFT[0] → texFFT[1] → cached kernel
	DispatchFFT(fftRowCS[fftVariant].get(), texFFT[0].get(), texFFT[1].get(), currentFFTResolution);
	DispatchFFT(fftColCS[fftVariant].get(), texFFT[1].get(), cache.texture.get(), currentFFTResolution);

	cache.kernelScale = data.KernelScale;
	cache.apertureSize = data.ApertureSize;
	cache.apertureRotation = data.ApertureRotation;
	cache.apertureBlades = data.ApertureBlades;
	cache.valid = true;
}

void LensFlare::DrawFast(TextureInfo& inout_tex, LensFlareCB& data)
{
	std::ignore = inout_tex;
	auto context = globals::d3d::context;
	uint halfW = texThreshold->desc.Width;
	uint halfH = texThreshold->desc.Height;
	uint quarterW = texBlurTemp->desc.Width;
	uint quarterH = texBlurTemp->desc.Height;

	std::array<ID3D11ShaderResourceView*, 1> srvs = { nullptr };
	std::array<ID3D11UnorderedAccessView*, 1> uavs = { nullptr };

	auto resetViews = [&]() {
		srvs.fill(nullptr);
		uavs.fill(nullptr);
		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	};

	// === Pass 2: Ghost + Halo — half res → half res ===
	{
		data.OutputWidth = (float)halfW;
		data.OutputHeight = (float)halfH;
		data.InputWidth = (float)halfW;
		data.InputHeight = (float)halfH;
		lensFlareCB->Update(data);
		auto cb = lensFlareCB->CB();
		context->CSSetConstantBuffers(1, 1, &cb);

		srvs.at(0) = texThreshold->srv.get();
		uavs.at(0) = texGhostHalo->uav.get();
		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(ghostHaloCS.get(), nullptr, 0);
		context->Dispatch((halfW + 7) >> 3, (halfH + 7) >> 3, 1);
		resetViews();
	}

	// === Pass 3: Kawase blur ===
	if (!debugsettings.disableBlur && AllShadersReady({ &blurDownCS, &blurUpCS })) {
		for (int iter = 0; iter < debugsettings.blurIterations; iter++) {
			data.OutputWidth = (float)quarterW;
			data.OutputHeight = (float)quarterH;
			data.InputWidth = (float)halfW;
			data.InputHeight = (float)halfH;
			lensFlareCB->Update(data);
			auto cb = lensFlareCB->CB();
			context->CSSetConstantBuffers(1, 1, &cb);

			srvs.at(0) = texGhostHalo->srv.get();
			uavs.at(0) = texBlurTemp->uav.get();
			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
			context->CSSetShader(blurDownCS.get(), nullptr, 0);
			context->Dispatch((quarterW + 7) >> 3, (quarterH + 7) >> 3, 1);
			resetViews();

			data.OutputWidth = (float)halfW;
			data.OutputHeight = (float)halfH;
			data.InputWidth = (float)quarterW;
			data.InputHeight = (float)quarterH;
			lensFlareCB->Update(data);
			cb = lensFlareCB->CB();
			context->CSSetConstantBuffers(1, 1, &cb);

			srvs.at(0) = texBlurTemp->srv.get();
			uavs.at(0) = texGhostHalo->uav.get();
			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
			context->CSSetShader(blurUpCS.get(), nullptr, 0);
			context->Dispatch((halfW + 7) >> 3, (halfH + 7) >> 3, 1);
			resetViews();
		}
	}
}

void LensFlare::DrawQuality(TextureInfo& inout_tex, LensFlareCB& data)
{
	std::ignore = inout_tex;
	auto context = globals::d3d::context;

	const uint targetRes = NormaliseFFTResolution(settings.FFTResolution);
	if (!FFTShadersReady(targetRes))
		return;

	uint N = currentFFTResolution;
	uint halfW = texThreshold->desc.Width;
	uint halfH = texThreshold->desc.Height;

	// Handle FFT resolution change
	if (targetRes != currentFFTResolution || !texSceneFFT) {
		CreateFFTTextures(targetRes);
		N = targetRes;
	}

	const uint fftVariant = GetFFTVariant(N);
	data.FFTResolution = N;

	const auto groups = KernelGroups(data.ActiveGhostMask);

	for (size_t i = 0; i < bokehFFTCache.size(); ++i) {
		if (bokehFFTDirty || i >= groups.size())
			bokehFFTCache[i].valid = false;
		if (i >= groups.size())
			bokehFFTCache[i].texture.reset();
	}
	bokehFFTDirty = false;

	// === Step 1: Threshold scene → FFT format (RG32F, N×N) ===
	if (fftThresholdCS) {
		data.OutputWidth = (float)N;
		data.OutputHeight = (float)N;
		data.InputWidth = (float)halfW;
		data.InputHeight = (float)halfH;
		lensFlareCB->Update(data);
		auto cb = lensFlareCB->CB();
		context->CSSetConstantBuffers(1, 1, &cb);

		ID3D11ShaderResourceView* srv = texThreshold->srv.get();
		ID3D11UnorderedAccessView* uav = texFFT[0]->uav.get();
		context->CSSetShaderResources(0, 1, &srv);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(fftThresholdCS.get(), nullptr, 0);
		context->Dispatch((N + 7) >> 3, (N + 7) >> 3, 1);

		srv = nullptr;
		uav = nullptr;
		context->CSSetShaderResources(0, 1, &srv);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	}

	// === Step 2: Forward FFT scene → cache in texSceneFFT ===
	{
		DispatchFFT(fftRowCS[fftVariant].get(), texFFT[0].get(), texFFT[1].get(), N);
		DispatchFFT(fftColCS[fftVariant].get(), texFFT[1].get(), texSceneFFT.get(), N);
	}

	// === Step 3: Per-group convolution loop ===
	float originalHaloStrength = data.HaloStrength;

	for (int gi = 0; gi < (int)groups.size(); gi++) {
		const auto& group = groups[gi];

		// Update CB for this group
		data.KernelScale = group.kernelScale;
		data.ActiveGhostMask = group.ghostMask;
		if (gi > 0)
			data.HaloStrength = 0.f;  // Halo only in first group

		auto& cache = bokehFFTCache[gi];
		PrepareBokehFFT(cache, data);

		// 3b: Frequency-domain multiply (scene × bokeh)
		if (fftMultiplyCS) {
			std::array<ID3D11ShaderResourceView*, 2> mulSrvs = { texSceneFFT->srv.get(), cache.texture->srv.get() };
			std::array<ID3D11UnorderedAccessView*, 1> mulUavs = { texFFT[1]->uav.get() };

			context->CSSetShaderResources(0, (uint)mulSrvs.size(), mulSrvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)mulUavs.size(), mulUavs.data(), nullptr);
			context->CSSetShader(fftMultiplyCS.get(), nullptr, 0);
			context->Dispatch((N + 7) >> 3, (N + 7) >> 3, 1);

			mulSrvs.fill(nullptr);
			mulUavs.fill(nullptr);
			context->CSSetShaderResources(0, (uint)mulSrvs.size(), mulSrvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)mulUavs.size(), mulUavs.data(), nullptr);
		}

		// 3c: Inverse FFT
		DispatchFFT(fftRowInvCS[fftVariant].get(), texFFT[1].get(), texFFT[0].get(), N);
		DispatchFFT(fftColInvCS[fftVariant].get(), texFFT[0].get(), texFFT[1].get(), N);

		// 3d: Compose IFFT result → additive into texGhostHalo
		if (auto* composeCS = gi == 0 ? fftGhostComposeFirstCS.get() : fftGhostComposeCS.get()) {
			data.OutputWidth = (float)halfW;
			data.OutputHeight = (float)halfH;
			data.InputWidth = (float)N;
			data.InputHeight = (float)N;
			lensFlareCB->Update(data);
			auto cb = lensFlareCB->CB();
			context->CSSetConstantBuffers(1, 1, &cb);

			// t0 = IFFT result (RG32F)
			std::array<ID3D11ShaderResourceView*, 1> srvs = { texFFT[1]->srv.get() };
			std::array<ID3D11UnorderedAccessView*, 1> uavs = { texGhostHalo->uav.get() };

			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
			context->CSSetShader(composeCS, nullptr, 0);
			context->Dispatch((halfW + 7) >> 3, (halfH + 7) >> 3, 1);

			srvs.fill(nullptr);
			uavs.fill(nullptr);
			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		}
	}

	// Restore original halo strength for subsequent passes
	data.HaloStrength = originalHaloStrength;
}

void LensFlare::Draw(TextureInfo& inout_tex)
{
	if (!AllShadersReady({ &thresholdCS, &ghostHaloCS, &blurDownCS, &blurUpCS }))
		return;
	idleFrames = 0;
	if (!EnsureTextures())
		return;

	auto state = globals::state;
	auto context = globals::d3d::context;

	globals::profiler->BeginPass("PostProcessing::LensFlare");
	state->BeginPerfEvent("Lens Flare");

	D3D11_TEXTURE2D_DESC inputDesc;
	inout_tex.tex->GetDesc(&inputDesc);
	uint fullW = inputDesc.Width;
	uint fullH = inputDesc.Height;
	uint halfW = texThreshold->desc.Width;
	uint halfH = texThreshold->desc.Height;

	// Build base constant buffer data
	LensFlareCB data = BuildConstants(fullW, fullH);
	data.FFTResolution = currentFFTResolution;
	const GhostMode mode = static_cast<GhostMode>(settings.GhostModeInt.Get());

	std::array<ID3D11ShaderResourceView*, 1> srvs = { nullptr };
	std::array<ID3D11UnorderedAccessView*, 1> uavs = { nullptr };
	std::array<ID3D11SamplerState*, 2> samplers = { colorSampler.get(), borderSampler.get() };

	auto resetViews = [&]() {
		srvs.fill(nullptr);
		uavs.fill(nullptr);
		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	};

	context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());

	// === Pass 1: Threshold — full res input → half res output ===
	{
		data.OutputWidth = (float)halfW;
		data.OutputHeight = (float)halfH;
		data.InputWidth = (float)fullW;
		data.InputHeight = (float)fullH;
		lensFlareCB->Update(data);
		auto cb = lensFlareCB->CB();
		context->CSSetConstantBuffers(1, 1, &cb);

		srvs.at(0) = inout_tex.srv;
		uavs.at(0) = texThreshold->uav.get();
		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(thresholdCS.get(), nullptr, 0);
		context->Dispatch((halfW + 7) >> 3, (halfH + 7) >> 3, 1);
		resetViews();
	}

	// === Ghost + Halo generation (mode-dependent) ===
	if (debugsettings.disableGhosts) {
		const FLOAT clearColor[4]{};
		context->ClearUnorderedAccessViewFloat(texGhostHalo->uav.get(), clearColor);
	} else if ((mode == GhostMode::Quality || mode == GhostMode::Ultra) &&
			   FFTShadersReady(NormaliseFFTResolution(settings.FFTResolution))) {
		DrawQuality(inout_tex, data);
	} else {
		DrawFast(inout_tex, data);
	}

	// Cleanup
	resetViews();
	auto nullCB = (ID3D11Buffer*)nullptr;
	samplers.fill(nullptr);
	context->CSSetConstantBuffers(1, 1, &nullCB);
	context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
	context->CSSetShader(nullptr, nullptr, 0);

	inout_tex = { texGhostHalo->resource.get(), texGhostHalo->srv.get() };
	state->EndPerfEvent();
	globals::profiler->EndPass();
	outputReady = true;
}
