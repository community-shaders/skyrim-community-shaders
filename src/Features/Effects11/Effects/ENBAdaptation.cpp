#include "ENBAdaptation.h"
#include "Features/Upscaling/LegacyRenderScale.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "../EffectManager.h"
#include "../SettingManager.h"
#include "../TextureManager.h"
#include "Features/Effects11.h"
#include "Features/SkySync.h"
#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

namespace
{
	constexpr float kSunMaskMarginRadians = DirectX::XMConvertToRadians(0.75f);
}

void ENBAdaptation::Execute()
{
	const auto [texturePreviousName, textureAdaptationName] = GetTextureNames();
	const bool hasHistory = outputTextureName != nullptr;
	outputTextureName = nullptr;

	auto& textureManager = TextureManager::GetSingleton();

	auto* currentSRV = textureManager.GetDownsampleTextureBlurry();
	if (!currentSRV) {
		return;
	}

	// Adaptation measures the frame without the procedural sun disc, so the disc does not darken it
	currentSRV = MaskProceduralSun(currentSRV);

	SetShaderResourceVariable("TextureCurrent", currentSRV);

	// Without Downsample, Draw can still sample the masked scene directly
	if (textureCurrent.texture && ExecuteTechnique("Downsample", textureCurrent))
		SetShaderResourceVariable("TextureCurrent", textureCurrent.srv.get());

	// Set input texture (previous frame's adaptation value)
	auto* texturePrevious = textureManager.GetCommonTexture(texturePreviousName);
	if (!texturePrevious || !texturePrevious->rtv) {
		return;
	}
	if (!hasHistory) {
		static constexpr float neutral[4] = { 1.0f };
		globals::d3d::context->ClearRenderTargetView(texturePrevious->rtv.get(), neutral);
	}
	SetShaderResourceVariable("TexturePrevious", texturePrevious->srv.get());

	// Execute adaptation technique, writing to output texture
	auto* textureAdaptation = textureManager.GetCommonTexture(textureAdaptationName);
	if (!textureAdaptation) {
		return;
	}
	if (ExecuteTechnique("Draw", *textureAdaptation))
		outputTextureName = textureAdaptationName;
}

std::pair<const char*, const char*> ENBAdaptation::GetTextureNames() const
{
	const bool swap = outputTextureName && std::string_view(outputTextureName) == "TextureAdaptationSwap";
	return swap ? std::pair{ "TextureAdaptationSwap", "TextureAdaptation" } : std::pair{ "TextureAdaptation", "TextureAdaptationSwap" };
}

ID3D11ShaderResourceView* ENBAdaptation::GetOutputSRV() const
{
	if (!outputTextureName)
		return nullptr;
	auto* texture = TextureManager::GetSingleton().FindCommonTexture(outputTextureName);
	return texture ? texture->srv.get() : nullptr;
}

bool ENBAdaptation::EnsureSunMaskResources()
{
	if (!textureSunMasked.texture || !textureSunMasked.rtv || !textureSunMasked.srv)
		return false;

	if (!sunMaskPS && !sunMaskPSFailed) {
		sunMaskPS = static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Effects11\\AdaptationSunMaskPS.hlsl", {}, "ps_5_0"));
		if (!sunMaskPS) {
			logger::error("[EFFECTS11] Failed to compile AdaptationSunMaskPS.hlsl; the procedural sun stays visible to adaptation");
			sunMaskPSFailed = true;
		}
	}
	if (!sunMaskPS)
		return false;

	auto device = globals::d3d::device;

	if (!sunMaskCB) {
		D3D11_BUFFER_DESC cbDesc{};
		cbDesc.ByteWidth = sizeof(SunMaskCB);
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(device->CreateBuffer(&cbDesc, nullptr, sunMaskCB.put())))
			return false;
		Util::SetResourceName(sunMaskCB.get(), "ENBAdaptation::SunMaskCB");
	}

	if (!sunMaskSampler) {
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&samplerDesc, sunMaskSampler.put())))
			return false;
		Util::SetResourceName(sunMaskSampler.get(), "ENBAdaptation::SunMaskSampler");
	}

	return true;
}

bool ENBAdaptation::SunMaskConstants(SunMaskCB& a_out) const
{
	const auto& frame = Snapshot::FrameCamera::Post();
	a_out.CameraViewProj = frame.GetCameraViewProj();
	a_out.CameraViewProjInverse = frame.GetCameraViewProjInverse();
	// The part of the screen the image covers: all of it after the upscale, and always in native.
	const auto area = LegacyRenderScale::Addressing();
	a_out.DynamicResolution = float4{ area.Width(), area.Height(), 1.0f / area.Width(), 1.0f / area.Height() };
	// No pixel is nearer the sun than a cosine above 1: the shader returns every pixel as it is.
	a_out.SunDirection = float4{ 0.0f, 0.0f, 1.0f, 0.0f };
	a_out.MaskParams = float4{ 2.0f, 0.0f, 0.0f, 0.0f };

	auto& settingManager = SettingManager::GetSingleton();
	const auto& effects11 = globals::features::effects11;
	if (!effects11.enableEffect || !settingManager.GetValue<bool>("EnableProceduralSun", "EFFECT"))
		return false;

	// Adaptation runs after the world pass, so gate on an exterior sky rather than State::inWorld
	const auto& game = Effects11::FrameBlock();
	if (!game.hasSky || game.skyMode != static_cast<std::uint32_t>(RE::Sky::Mode::kFull) || !game.hasSun || !game.sunPlaced)
		return false;
	if (game.sunVisibility <= 0.0f)
		return false;

	const auto sunDirection = game.sunDirection;
	const float maskAngle = effects11.proceduralSunAngularRadius + kSunMaskMarginRadians;
	const float sampleAngle = maskAngle + kSunMaskMarginRadians;
	a_out.SunDirection = float4{ sunDirection.x, sunDirection.y, sunDirection.z, 0.0f };
	a_out.MaskParams = float4{ std::cos(maskAngle), std::cos(sampleAngle), std::sin(sampleAngle), 0.0f };
	return true;
}

ID3D11ShaderResourceView* ENBAdaptation::MaskProceduralSun(ID3D11ShaderResourceView* a_source)
{
	SunMaskCB constants{};
	if (!SunMaskConstants(constants))
		return a_source;

	if (!EnsureSunMaskResources())
		return a_source;

	auto context = globals::d3d::context;

	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(context->Map(sunMaskCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
		return a_source;
	*static_cast<SunMaskCB*>(mapped.pData) = constants;
	context->Unmap(sunMaskCB.get(), 0);

	auto& effectManager = EffectManager::GetSingleton();

	D3D11_VIEWPORT viewport{};
	viewport.Width = static_cast<float>(kSunMaskSize);
	viewport.Height = static_cast<float>(kSunMaskSize);
	viewport.MaxDepth = 1.0f;
	context->RSSetViewports(1, &viewport);

	ID3D11RenderTargetView* rtv = textureSunMasked.rtv.get();
	context->OMSetRenderTargets(1, &rtv, nullptr);
	context->OMSetDepthStencilState(nullptr, 0);
	context->RSSetState(effectManager.rasterizerState.get());
	context->OMSetBlendState(effectManager.blendState.get(), nullptr, 0xFFFFFFFF);

	UINT stride = sizeof(float) * 5;
	UINT offset = 0;
	ID3D11Buffer* vertexBuffers[] = { effectManager.quadVertexBuffer.get() };
	context->IASetVertexBuffers(0, 1, vertexBuffers, &stride, &offset);
	context->IASetInputLayout(effectManager.inputLayout.get());
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

	context->VSSetShader(effectManager.copyVertexShader.get(), nullptr, 0);
	context->PSSetShader(sunMaskPS, nullptr, 0);
	context->PSSetShaderResources(0, 1, &a_source);
	ID3D11SamplerState* samplers[] = { sunMaskSampler.get() };
	context->PSSetSamplers(0, 1, samplers);
	ID3D11Buffer* constantBuffers[] = { sunMaskCB.get() };
	context->PSSetConstantBuffers(0, 1, constantBuffers);

	globals::profiler->BeginPass("Effects11::AdaptationSunMask");
	context->Draw(4, 0);
	globals::profiler->EndPass();

	ID3D11RenderTargetView* nullRTV = nullptr;
	context->OMSetRenderTargets(1, &nullRTV, nullptr);
	ID3D11ShaderResourceView* nullSRV = nullptr;
	context->PSSetShaderResources(0, 1, &nullSRV);

	return textureSunMasked.srv.get();
}

void ENBAdaptation::ClearShaderCache()
{
	if (sunMaskPS) {
		sunMaskPS->Release();
		sunMaskPS = nullptr;
	}
	sunMaskPSFailed = false;
}

void ENBAdaptation::UpdateEffectVariables()
{
	auto& settingManager = SettingManager::GetSingleton();

	if (!idsCached) {
		idForceMinMax = settingManager.GetSettingID("ForceMinMaxValues", "ADAPTATION");
		idAdaptTime = settingManager.GetSettingID("AdaptationTime", "ADAPTATION");
		idAdaptMin = settingManager.GetSettingID("AdaptationMin", "ADAPTATION");
		idAdaptMax = settingManager.GetSettingID("AdaptationMax", "ADAPTATION");
		idAdaptSens = settingManager.GetSettingID("AdaptationSensitivity", "ADAPTATION");
		idsCached = true;
	}

	auto forceMinMaxValues = settingManager.GetValue<bool>(idForceMinMax);

	float adaptationTime = settingManager.GetValue<float>(idAdaptTime);
	// Visual-only: the eye adapts by the render delta (0 while paused).
	float deltaTime = Snapshot::VisualDelta();

	float4 adaptationParameters{};
	adaptationParameters.x = !forceMinMaxValues ? 0.0f : settingManager.GetValue<float>(idAdaptMin);
	adaptationParameters.y = !forceMinMaxValues ? 65535.0f : settingManager.GetValue<float>(idAdaptMax);
	adaptationParameters.z = settingManager.GetValue<float>(idAdaptSens);
	adaptationParameters.w = (outputTextureName || graphHistory) && adaptationTime > 0.0f ? std::clamp(deltaTime / adaptationTime, 0.0f, 1.0f) : 1.0f;

	SetVectorVariable("AdaptationParameters", &adaptationParameters, sizeof(adaptationParameters));
}

void ENBAdaptation::CreateEffectTextures()
{
	outputTextureName = nullptr;
	graphHistory = false;
	textureCurrent = CreateTexture(16, 16, DXGI_FORMAT_R32_FLOAT, "ENBAdaptation::TextureCurrent");
	textureSunMasked = CreateTexture(kSunMaskSize, kSunMaskSize, DXGI_FORMAT_R11G11B10_FLOAT, "ENBAdaptation::TextureSunMasked");
}
