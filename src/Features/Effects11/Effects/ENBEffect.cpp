#include "ENBEffect.h"
#include "Snapshot/EngineReads.h"

#include "Features/Effects11.h"

#include "../EffectManager.h"
#include "../SettingManager.h"
#include "../TextureManager.h"
#include "Globals.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "Utils/Game.h"

void ENBEffect::Execute()
{
	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);

	auto& textureManager = TextureManager::GetSingleton();

	auto textureSDRTemp = textureManager.GetCommonTexture("TextureSDRTemp");
	auto textureSDRTemp2 = textureManager.GetCommonTexture("TextureSDRTemp2");

	if (!textureSDRTemp || !textureSDRTemp2) {
		return;
	}

	// Engine target fields can be tripwire handles: effects and DXVK take the wrapped objects.
	auto textureOriginal = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	textureOriginal.SRV = REX::W32::AsW32(RenderGraph::Engine::Tripwire::Unwrap(textureOriginal.SRV));

	if (!textureOriginal.SRV) {
		return;
	}

	// Execute with: input (16bit HDR), output (10bit SDR), temp (10bit SDR)
	[[maybe_unused]] auto [executed, inOutput, inTemp] = ExecuteTechniqueSequence(GetSelectedTechnique(), REX::W32::AsReal(textureOriginal.SRV), *textureSDRTemp, *textureSDRTemp2);

	if (executed && !inOutput) {
		textureManager.SwapTextures("TextureSDRTemp", "TextureSDRTemp2");
	} else if (!executed) {
		// Side-target-only sequences leave TextureSDRTemp holding an earlier frame, so fall back to this one
		EffectManager::GetSingleton().CopyTexture(REX::W32::AsReal(textureOriginal.SRV), textureSDRTemp->rtv.get(), false);
	}
}

void ENBEffect::UpdateEffectVariables()
{
	float4 params01[7]{};

	const auto& frame = Effects11::FrameBlock();
	const auto& data = frame.imageSpace;
	auto& baseData = data.baseData;

	auto& modAmount = data.modAmount;
	auto& modData = data.modData;

	params01[2].x = baseData.hdr.receiveBloomThreshold;
	params01[2].y = baseData.hdr.white * frame.reinhardWhiteScale;

	params01[3].x = baseData.cinematic.saturation;
	params01[3].z = baseData.cinematic.contrast;
	params01[3].w = baseData.cinematic.brightness;

	params01[4] = float4{ baseData.tint.color.red,
		baseData.tint.color.green,
		baseData.tint.color.blue,
		baseData.tint.amount };

	params01[5] = float4{ modData.data[RE::ImageSpaceModData::kFadeR] * modAmount,
		modData.data[RE::ImageSpaceModData::kFadeG] * modAmount,
		modData.data[RE::ImageSpaceModData::kFadeB] * modAmount,
		modData.data[RE::ImageSpaceModData::kFadeAmount] * modAmount };

	params01[6] = float4{ 1, 1, 1, 1 };

	SetVectorVariable("Params01", &params01, sizeof(params01));

	auto& textureManager = TextureManager::GetSingleton();
	auto& settingManager = SettingManager::GetSingleton();

	if (!idsCached) {
		idBloomAmount = settingManager.GetSettingID("Amount", "BLOOM");
		idLensAmount = settingManager.GetSettingID("Amount", "LENS");
		idEnableBloom = settingManager.GetSettingID("EnableBloom", "EFFECT");
		idEnableLens = settingManager.GetSettingID("EnableLens", "EFFECT");
		idEnableAdaptation = settingManager.GetSettingID("EnableAdaptation", "EFFECT");
		idsCached = true;
	}

	float4 enbParams01{};
	enbParams01.x = settingManager.GetInterpolatedTimeOfDayValue("Amount", "BLOOM");
	enbParams01.y = settingManager.GetInterpolatedTimeOfDayValue("Amount", "LENS");

	SetVectorVariable("ENBParams01", &enbParams01, sizeof(enbParams01));

	auto bindTextureIfEnabled = [&](uint32_t settingID, const char* shaderVar, const char* textureName) {
		ID3D11ShaderResourceView* srv = nullptr;
		if (settingID != 0xFFFFFFFF && settingManager.GetValue<bool>(settingID)) {
			auto* texture = textureManager.FindCommonTexture(textureName);
			srv = texture ? texture->srv.get() : nullptr;
		}
		SetShaderResourceVariable(shaderVar, srv);
	};

	auto& effectManager = EffectManager::GetSingleton();
	bindTextureIfEnabled(effectManager.enbBloom.IsCompiled() && effectManager.enbBloom.HasOutput() ? idEnableBloom : 0xFFFFFFFF, "TextureBloom", "TextureBloom");
	bindTextureIfEnabled(effectManager.enbLens.IsCompiled() && effectManager.enbLens.HasOutput() ? idEnableLens : 0xFFFFFFFF, "TextureLens", "TextureLens");

	const bool useAdaptation = idEnableAdaptation != 0xFFFFFFFF && settingManager.GetValue<bool>(idEnableAdaptation) && effectManager.enbAdaptation.IsCompiled();
	SetShaderResourceVariable("TextureAdaptation", useAdaptation ? effectManager.enbAdaptation.GetOutputSRV() : nullptr);

	SetShaderResourceVariable("TextureOriginal", RenderGraph::Engine::Tripwire::Unwrap(CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].SRV));
}