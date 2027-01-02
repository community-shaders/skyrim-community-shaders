#include "ENBDepthOfField.h"
#include "Snapshot/Publication.h"

#include "../SettingManager.h"

static constexpr std::array<std::string_view, 3> FocusTechniques = { "Aperture", "ReadFocus", "Focus" };

bool ENBDepthOfField::Apply()
{
	apertureValid = false;
	focusValid = false;
	const bool applied = EffectBase::Apply();

	// Lowest name keeps the fallback deterministic across unordered_map iteration
	fallbackTechnique.clear();
	for (const auto& name : techniques | std::views::keys)
		if (std::ranges::find(FocusTechniques, name) == FocusTechniques.end() && (fallbackTechnique.empty() || name < fallbackTechnique))
			fallbackTechnique = name;

	return applied;
}

void ENBDepthOfField::UpdateEffectVariables()
{
	auto& settingManager = SettingManager::GetSingleton();

	if (!idsCached) {
		idApertureTime = settingManager.GetSettingID("ApertureTime", "DEPTHOFFIELD");
		idFocusingTime = settingManager.GetSettingID("FocusingTime", "DEPTHOFFIELD");
		idsCached = true;
	}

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
