#include "SoftGlow.h"

#include "CSEditor/SceneManager/CustomSceneControls.h"
#include "Features/PostProcessing.h"
#include "HistogramAutoExposure.h"
#include "I18n/I18n.h"
#include "LocalExposure.h"
#include "RasterPass.h"
#include "State.h"
#include "Util.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SoftGlow::Settings,
	Strength,
	Spread,
	BrightsOnly,
	ShadowLift,
	Tint)

#define I18N_KEY_PREFIX "feature.post_processing.soft_glow."

namespace
{
	/// A slider as the presets and the scene entries address it.
	struct Control
	{
		const char* key;
		float SoftGlow::Settings::* member;
	};
	constexpr std::array kControls{
		Control{ "Strength", &SoftGlow::Settings::Strength },
		Control{ "Spread", &SoftGlow::Settings::Spread },
		Control{ "BrightsOnly", &SoftGlow::Settings::BrightsOnly },
		Control{ "ShadowLift", &SoftGlow::Settings::ShadowLift },
		Control{ "Tint", &SoftGlow::Settings::Tint },
	};

	/// Starting points for the sliders, in the order Natural, Dreamy, Film, Veil.
	constexpr std::array kPresets{
		SoftGlow::Settings{ .Strength = 0.20f, .Spread = 0.55f, .BrightsOnly = 0.35f, .ShadowLift = 0.05f, .Tint = 0.10f },
		SoftGlow::Settings{ .Strength = 0.45f, .Spread = 0.75f, .BrightsOnly = 0.15f, .ShadowLift = 0.10f, .Tint = 0.15f },
		SoftGlow::Settings{ .Strength = 0.40f, .Spread = 0.30f, .BrightsOnly = 0.80f, .ShadowLift = 0.00f, .Tint = 0.35f },
		SoftGlow::Settings{ .Strength = 0.10f, .Spread = 0.10f, .BrightsOnly = 0.00f, .ShadowLift = 0.90f, .Tint = 0.00f },
	};
	/// Sliders that must still match for an edited look to be named after its preset.
	constexpr int kRelatedMatches = 3;

	struct PresetMatch
	{
		int preset = -1;
		bool exact = false;
	};

	/** @brief The preset @p values are, or were edited from. Read off the values, so it holds after a reload and per scene. */
	PresetMatch MatchPreset(const SoftGlow::Settings& values)
	{
		constexpr float kTolerance = 5e-4f;
		PresetMatch best;
		int bestMatches = kRelatedMatches - 1;
		for (size_t i = 0; i < kPresets.size(); ++i) {
			const auto matches = static_cast<int>(std::ranges::count_if(kControls, [&](const Control& control) {
				return std::abs(values.*control.member - kPresets[i].*control.member) <= kTolerance;
			}));
			if (matches > bestMatches) {
				bestMatches = matches;
				best = { static_cast<int>(i), matches == static_cast<int>(kControls.size()) };
			}
		}
		return best;
	}
}

void SoftGlow::DrawPresets()
{
	const std::vector<std::string> settingPath{ GetType(), "settings" };
	const bool scene = CustomSceneControls::IsEditingScene();

	// On a scene page the members hold whatever is on screen right now, so the page's own entries are read instead.
	std::optional<Settings> shown = settings;
	if (scene) {
		Settings stored;
		for (const auto& control : kControls) {
			const auto value = CustomSceneControls::GetSceneFloat({ "PostProcessing", settingPath, control.key });
			if (!value) {
				shown.reset();
				break;
			}
			stored.*control.member = *value;
		}
		if (shown)
			shown = stored;
	}
	const auto match = shown ? MatchPreset(*shown) : PresetMatch{};

	const std::array<Util::Segment, kPresets.size()> segments{ {
		{ .label = T(TKEY("preset_natural"), "Natural"), .tooltip = T(TKEY("preset_natural_tooltip"), "A light softness you mostly notice when it is turned off.") },
		{ .label = T(TKEY("preset_dreamy"), "Dreamy"), .tooltip = T(TKEY("preset_dreamy_tooltip"), "A strong, wide glow over the whole picture with gently lifted shadows.") },
		{ .label = T(TKEY("preset_film"), "Film"), .tooltip = T(TKEY("preset_film_tooltip"), "A tight, warm glow around lights and bright edges. Shadows keep their depth.") },
		{ .label = T(TKEY("preset_veil"), "Veil"), .tooltip = T(TKEY("preset_veil_tooltip"), "An even, misty veil over the darks with the picture kept sharp. Try Strength 0.06 in daylight and 0.15 at night.") },
	} };
	const char* names[] = { segments[0].label, segments[1].label, segments[2].label, segments[3].label };

	ImGui::SeparatorText(T(TKEY("section_presets"), "Presets"));
	const int clicked = Util::SegmentedControl("##SoftGlowPresets", segments, match.exact ? match.preset : -1, { .marked = match.preset });

	if (scene && !shown)
		Util::SettingHint(T(TKEY("preset_scene_empty"), "This scene does not set all five sliders. A preset sets them for this scene only."), false);
	else if (match.exact)
		Util::SettingHint(T(TKEY("preset_hint"), "A preset only moves the sliders below."), false);
	else if (match.preset >= 0)
		Util::SettingHint(I18n::GetSingleton()->Format("feature.post_processing.soft_glow.preset_edited", { { "preset", names[match.preset] } }, "{preset}, edited.").c_str(), false);
	else
		Util::SettingHint(T(TKEY("preset_custom"), "Custom values."), false);

	if (clicked < 0)
		return;

	const auto& preset = kPresets[clicked];
	std::array<CustomSceneControls::FloatSetting, kControls.size()> values;
	for (size_t i = 0; i < kControls.size(); ++i)
		values[i] = { { "PostProcessing", settingPath, kControls[i].key }, preset.*kControls[i].member };
	if (scene) {
		CustomSceneControls::SetSceneFloats(values);
	} else {
		settings = preset;
		CustomSceneControls::RecordBaselineFloats(values);
	}
}

void SoftGlow::DrawSettings()
{
	DrawPresets();

	ImGui::SeparatorText(T(TKEY("section_glow"), "Glow"));
	ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &settings.Strength, 0.f, 1.f, "%.2f");
	Util::HoverTip(T(TKEY("strength_tooltip"), "How much of the light is spread out. At 0 the picture is untouched and the effect costs nothing. To use Soft Glow in some scenes only, keep it enabled with Strength 0 here and raise it in those scenes."));
	ImGui::SliderFloat(T(TKEY("spread"), "Spread"), &settings.Spread, 0.f, 1.f, "%.2f");
	Util::HoverTip(T(TKEY("spread_tooltip"), "How far the light travels, from a tight glow around edges to a wide haze across the screen."));
	ImGui::SliderFloat(T(TKEY("brights_only"), "Brights Only"), &settings.BrightsOnly, 0.f, 1.f, "%.2f");
	Util::HoverTip(T(TKEY("brights_only_tooltip"), "0 softens the whole picture. 1 lets only lights, the sky and other bright areas glow."));
	ImGui::SliderFloat(T(TKEY("shadow_lift"), "Shadow Lift"), &settings.ShadowLift, 0.f, 1.f, "%.2f");
	Util::HoverTip(T(TKEY("shadow_lift_tooltip"), "Lays an even veil of glow over dark areas. This is the only slider that adds light, and Strength scales it too."));
	ImGui::SliderFloat(T(TKEY("tint"), "Tint"), &settings.Tint, -1.f, 1.f, "%.2f");
	Util::HoverTip(T(TKEY("tint_tooltip"), "Colour of the glow: below 0 is cooler, above 0 is warmer."));
}

#undef I18N_KEY_PREFIX

void SoftGlow::RestoreDefaultSettings()
{
	settings = {};
}

void SoftGlow::LoadSettings(json& o_json)
{
	settings = o_json;
}

void SoftGlow::SaveSettings(json& o_json)
{
	o_json = settings;
}

float SoftGlow::GetManualExposure() const
{
	auto* localExposure = owner ? owner->GetPipelineFeature<LocalExposure>(PostProcessing::FeaturePipelineIndex::LocalExposure) : nullptr;
	return localExposure && localExposure->enabled ? localExposure->settings.Exposure : 1.0f;
}

bool SoftGlow::EnsureTextures()
{
	if (texGlow)
		return true;
	const uint32_t frame = globals::state->frameCount;
	if (frame - textureFailFrame < kTextureRetryFrames)
		return false;

	auto device = globals::d3d::device;
	try {
		D3D11_TEXTURE2D_DESC sceneDesc;
		REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN_COPY].texture)->GetDesc(&sceneDesc);

		const uint width = std::max(1u, (sceneDesc.Width + 1) / 2);
		const uint height = std::max(1u, (sceneDesc.Height + 1) / 2);
		mipCount = Util::MipChainLength(width, height, SoftGlowKernel::kMips);

		// Wide gradients band in packed float formats, so the chain is always 16 bits per channel.
		constexpr auto kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		const D3D11_TEXTURE2D_DESC desc{
			.Width = width,
			.Height = height,
			.MipLevels = mipCount,
			.ArraySize = 1,
			.Format = kFormat,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET
		};
		texGlow = std::make_unique<Texture2D>(desc, "PostProcessing::SoftGlow");
		for (uint i = 0; i < mipCount; ++i) {
			const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
				.Format = kFormat,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = i, .MipLevels = 1 }
			};
			DX::ThrowIfFailed(device->CreateShaderResourceView(texGlow->resource.get(), &srvDesc, mipSRVs[i].put()));
			Util::SetResourceName(mipSRVs[i].get(), "PostProcessing::SoftGlow Mip%u SRV", i);
			const D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{
				.Format = kFormat,
				.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = i }
			};
			DX::ThrowIfFailed(device->CreateRenderTargetView(texGlow->resource.get(), &rtvDesc, mipRTVs[i].put()));
			Util::SetResourceName(mipRTVs[i].get(), "PostProcessing::SoftGlow Mip%u RTV", i);
		}
	} catch (const std::exception& e) {
		logger::error("[PostProcessing] Could not create Soft Glow textures: {}", e.what());
		ReleaseTextures();
		textureFailFrame = frame;
		return false;
	}
	return true;
}

void SoftGlow::ReleaseTextures()
{
	outputReady = false;
	mipSRVs = {};
	mipRTVs = {};
	texGlow.reset();
}

void SoftGlow::ReleaseIdleResources()
{
	outputReady = false;
	if (texGlow && ++idleFrames > kIdleReleaseFrames)
		ReleaseTextures();
}

void SoftGlow::SetupResources()
{
	auto device = globals::d3d::device;

	softGlowCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SoftGlowCB>(), "Soft Glow Parameters");

	// Mirrored so a flat picture stays flat and a bright edge gains no light: clamping would count the edge
	// texels more than once in the downsample (+12% of a bright edge strip's light at full Spread).
	const D3D11_SAMPLER_DESC samplerDesc{
		.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
		.AddressU = D3D11_TEXTURE_ADDRESS_MIRROR,
		.AddressV = D3D11_TEXTURE_ADDRESS_MIRROR,
		.AddressW = D3D11_TEXTURE_ADDRESS_MIRROR,
		.MaxAnisotropy = 1,
		.MinLOD = 0,
		.MaxLOD = D3D11_FLOAT32_MAX
	};
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearSampler.put()));
	Util::SetResourceName(linearSampler.get(), "PostProcessing::SoftGlow LinearSampler");

	D3D11_BLEND_DESC blendDesc = {};
	blendDesc.RenderTarget[0] = {
		.BlendEnable = TRUE,
		.SrcBlend = D3D11_BLEND_ONE,
		.DestBlend = D3D11_BLEND_BLEND_FACTOR,
		.BlendOp = D3D11_BLEND_OP_ADD,
		.SrcBlendAlpha = D3D11_BLEND_ONE,
		.DestBlendAlpha = D3D11_BLEND_ZERO,
		.BlendOpAlpha = D3D11_BLEND_OP_ADD,
		.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL
	};
	DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, accumulateBlend.put()));
	Util::SetResourceName(accumulateBlend.get(), "PostProcessing::SoftGlow AccumulateBlend");

	CompileRasterShaders();
}

void SoftGlow::ClearShaderCache()
{
	outputReady = false;
	BumpShaderGeneration();
	{
		std::lock_guard lock(shaderMutex);
		for (auto* shader : { &sourcePS, &sourceMeteredPS, &downsamplePS, &upsamplePS })
			*shader = nullptr;
	}
	CompileRasterShaders();
}

void SoftGlow::CompileRasterShaders()
{
	const std::vector<PixelShaderCompileInfo> shaderInfos = {
		{ &sourcePS, "softglow.ps.hlsl", {}, "PS_Source" },
		{ &sourceMeteredPS, "softglow.ps.hlsl", { { "HAS_EXPOSURE", "" } }, "PS_Source" },
		{ &downsamplePS, "softglow.ps.hlsl", {}, "PS_Downsample" },
		{ &upsamplePS, "softglow.ps.hlsl", {}, "PS_Upsample" }
	};
	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\SoftGlow", {}, shaderInfos);
}

void SoftGlow::Draw(TextureInfo& inout_tex)
{
	if (!HasEffect()) {
		ReleaseIdleResources();
		return;
	}
	outputReady = false;
	if (!owner || !owner->GetFullscreenVS())
		return;
	if (!AllShadersReady({ &sourcePS, &sourceMeteredPS, &downsamplePS, &upsamplePS }))
		return;
	idleFrames = 0;
	if (!EnsureTextures())
		return;

	auto state = globals::state;
	auto context = globals::d3d::context;

	const auto weights = SoftGlowKernel::MipWeights(settings.Spread, static_cast<int>(mipCount));
	int usedMips = static_cast<int>(mipCount);
	while (usedMips > 1 && weights[usedMips - 1] <= 0.0f)
		--usedMips;

	state->BeginPerfEvent("Soft Glow");
	globals::profiler->BeginPass("PostProcessing::SoftGlow");

	SoftGlowCB cbData{ .BrightsOnly = std::clamp(settings.BrightsOnly, 0.0f, 1.0f), .ManualExposure = GetManualExposure(), .UpsampleScale = 1.0f };
	softGlowCB->Update(cbData);

	{
		PostProcessingRaster::RasterPass pass(context);
		auto* vs = owner->GetFullscreenVS();
		ID3D11Buffer* cb = softGlowCB->CB();
		ID3D11SamplerState* sampler = linearSampler.get();
		context->PSSetConstantBuffers(1, 1, &cb);
		context->PSSetSamplers(0, 1, &sampler);

		// The target goes first, so a mip is never bound as input and output at once.
		const auto drawMip = [&](int target, ID3D11ShaderResourceView* input) {
			pass.SetTargets({ mipRTVs[target].get() }, (float)std::max(1u, texGlow->desc.Width >> target), (float)std::max(1u, texGlow->desc.Height >> target));
			context->PSSetShaderResources(0, 1, &input);
			pass.Draw();
		};

		auto* exposure = owner->GetPipelineFeature<HistogramAutoExposure>(PostProcessing::FeaturePipelineIndex::AutoExposure);
		const bool metered = exposure && exposure->IsActive() && exposure->GetAdaptationSRV();
		if (metered) {
			ID3D11ShaderResourceView* adaptation = exposure->GetAdaptationSRV();
			ID3D11Buffer* exposureCB = exposure->GetConstantBuffer();
			context->PSSetShaderResources(1, 1, &adaptation);
			context->PSSetConstantBuffers(2, 1, &exposureCB);
		}
		pass.SetShaders(vs, metered ? sourceMeteredPS.get() : sourcePS.get());
		drawMip(0, inout_tex.srv);

		pass.SetShaders(vs, downsamplePS.get());
		for (int i = 1; i < usedMips; ++i)
			drawMip(i, mipSRVs[i - 1].get());

		pass.SetShaders(vs, upsamplePS.get());
		for (int i = usedMips - 2; i >= 0; --i) {
			cbData.UpsampleScale = i == usedMips - 2 ? weights[usedMips - 1] : 1.0f;
			softGlowCB->Update(cbData);
			const float blendFactor[4] = { weights[i], weights[i], weights[i], 0.0f };
			pass.SetBlendState(accumulateBlend.get(), blendFactor);
			drawMip(i, mipSRVs[i + 1].get());
		}
	}

	globals::profiler->EndPass();
	state->EndPerfEvent();
	outputReady = true;
}
