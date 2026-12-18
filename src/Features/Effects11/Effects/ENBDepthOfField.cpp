#include "ENBDepthOfField.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "../EffectManager.h"
#include "../SettingManager.h"
#include "../TextureManager.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "State.h"

static constexpr std::array<std::string_view, 3> FocusTechniques = { "Aperture", "ReadFocus", "Focus" };

bool ENBDepthOfField::Apply()
{
	apertureValid = false;
	focusValid = false;
	apertureSRV = nullptr;
	const bool applied = EffectBase::Apply();

	// Lowest name keeps the fallback deterministic across unordered_map iteration
	fallbackTechnique.clear();
	for (const auto& name : techniques | std::views::keys)
		if (std::ranges::find(FocusTechniques, name) == FocusTechniques.end() && (fallbackTechnique.empty() || name < fallbackTechnique))
			fallbackTechnique = name;

	return applied;
}

void ENBDepthOfField::Execute()
{
	auto& textureManager = TextureManager::GetSingleton();

	auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	if (!renderer)
		return;

	// Engine target fields can be tripwire handles: effects and DXVK take the wrapped objects.
	auto textureMain = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	textureMain.texture = REX::W32::AsW32(RenderGraph::Engine::Tripwire::Unwrap(textureMain.texture));
	textureMain.SRV = REX::W32::AsW32(RenderGraph::Engine::Tripwire::Unwrap(textureMain.SRV));
	textureMain.RTV = REX::W32::AsW32(RenderGraph::Engine::Tripwire::Unwrap(textureMain.RTV));
	if (!textureMain.texture || !textureMain.SRV)
		return;

	auto* textureHDRTemp = textureManager.GetCommonTexture("TextureHDRTemp");
	auto* textureHDRTemp2 = textureManager.GetCommonTexture("TextureHDRTemp2");
	if (!textureHDRTemp || !textureHDRTemp2)
		return;

	// Only advance the history pair on frames that run DOF
	const bool swap = swapHistory;

	auto& textureApertureRead = effectTextureCache[swap ? "TextureApertureSwap" : "TextureAperture"];
	auto& textureApertureWrite = effectTextureCache[swap ? "TextureAperture" : "TextureApertureSwap"];
	auto& textureReadFocus = effectTextureCache["TextureReadFocus"];
	auto& textureFocusRead = effectTextureCache[swap ? "TextureFocusSwap" : "TextureFocus"];
	auto& textureFocusWrite = effectTextureCache[swap ? "TextureFocus" : "TextureFocusSwap"];

	if (!textureApertureRead.srv || !textureApertureRead.rtv || !textureApertureWrite.rtv || !textureReadFocus.rtv ||
		!textureFocusRead.srv || !textureFocusRead.rtv || !textureFocusWrite.rtv)
		return;

	// The two helpers can be omitted independently
	static constexpr float clearColor[4] = {};
	if (!apertureValid)
		globals::d3d::context->ClearRenderTargetView(textureApertureRead.rtv.get(), clearColor);
	if (!focusValid)
		globals::d3d::context->ClearRenderTargetView(textureFocusRead.rtv.get(), clearColor);

	SetShaderResourceVariable("TexturePrevious", textureApertureRead.srv.get());
	apertureValid = ExecuteTechnique("Aperture", textureApertureWrite);
	apertureSRV = apertureValid ? textureApertureWrite.srv.get() : nullptr;
	apertureFrame = globals::state->frameCount;

	SetShaderResourceVariable("TextureAperture", apertureSRV);
	const bool readFocus = ExecuteTechnique("ReadFocus", textureReadFocus);

	SetShaderResourceVariable("TexturePrevious", textureFocusRead.srv.get());
	SetShaderResourceVariable("TextureCurrent", readFocus ? textureReadFocus.srv.get() : nullptr);
	focusValid = ExecuteTechnique("Focus", textureFocusWrite);

	SetShaderResourceVariable("TextureFocus", focusValid ? textureFocusWrite.srv.get() : nullptr);
	SetShaderResourceVariable("TextureOriginal", REX::W32::AsReal(textureMain.SRV));

	auto [executed, inOutput, inTemp] = ExecuteTechniqueSequence(GetChainTechnique(), REX::W32::AsReal(textureMain.SRV), *textureHDRTemp, *textureHDRTemp2);

	if (executed && (inOutput || inTemp)) {
		auto* result = inOutput ? textureHDRTemp : textureHDRTemp2;
		EffectManager::GetSingleton().CopyToTarget(result->texture.get(), result->srv.get(), REX::W32::AsReal(textureMain.texture), REX::W32::AsReal(textureMain.RTV));
	}

	swapHistory = !swapHistory;
}

void ENBDepthOfField::UpdateEffectVariables()
{
	auto& settingManager = SettingManager::GetSingleton();

	if (!idsCached) {
		idApertureTime = settingManager.GetSettingID("ApertureTime", "DEPTHOFFIELD");
		idFocusingTime = settingManager.GetSettingID("FocusingTime", "DEPTHOFFIELD");
		idEnableAdaptation = settingManager.GetSettingID("EnableAdaptation", "EFFECT");
		idsCached = true;
	}

	// DOF runs before adaptation and sees its last completed output
	auto& adaptation = EffectManager::GetSingleton().enbAdaptation;
	ID3D11ShaderResourceView* adaptationSRV = nullptr;
	if (idEnableAdaptation != 0xFFFFFFFF && settingManager.GetValue<bool>(idEnableAdaptation) && adaptation.IsCompiled())
		adaptationSRV = adaptation.GetOutputSRV();
	SetShaderResourceVariable("TextureAdaptation", adaptationSRV);

	// Visual-only: the focus eases by the render delta (0 while paused).
	const float deltaTime = Snapshot::VisualDelta();
	auto blendFactor = [&](uint32_t settingID) {
		const float time = settingManager.GetValue<float>(settingID);
		return std::clamp(time > 0.0f ? deltaTime / time : 1.0f, 0.0f, 1.0f);
	};

	float4 dofParameters{};
	dofParameters.z = apertureValid ? blendFactor(idApertureTime) : 1.0f;
	dofParameters.w = focusValid ? blendFactor(idFocusingTime) : 1.0f;

	SetVectorVariable("DofParameters", &dofParameters, sizeof(dofParameters));
}

std::string ENBDepthOfField::GetChainTechnique() const
{
	return selectedTechniqueIndex < uiTechniques.size() ? GetSelectedTechnique() : fallbackTechnique;
}

ID3D11ShaderResourceView* ENBDepthOfField::GetApertureSRV() const
{
	return apertureFrame == globals::state->frameCount ? apertureSRV : nullptr;
}

void ENBDepthOfField::CreateEffectTextures()
{
	effectTextureCache["TextureAperture"] = CreateTexture(1, 1, DXGI_FORMAT_R32_FLOAT, "ENBDepthOfField::TextureAperture");
	effectTextureCache["TextureApertureSwap"] = CreateTexture(1, 1, DXGI_FORMAT_R32_FLOAT, "ENBDepthOfField::TextureApertureSwap");
	effectTextureCache["TextureReadFocus"] = CreateTexture(16, 16, DXGI_FORMAT_R32_FLOAT, "ENBDepthOfField::TextureReadFocus");
	effectTextureCache["TextureFocus"] = CreateTexture(1, 1, DXGI_FORMAT_R32_FLOAT, "ENBDepthOfField::TextureFocus");
	effectTextureCache["TextureFocusSwap"] = CreateTexture(1, 1, DXGI_FORMAT_R32_FLOAT, "ENBDepthOfField::TextureFocusSwap");
}
