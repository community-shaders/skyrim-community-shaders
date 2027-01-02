#include "VolumetricLighting.h"

#include "I18n/I18n.h"
#include "Utils/ThreadSide.h"

#define I18N_KEY_PREFIX "feature.volumetric_lighting."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VolumetricLighting::TextureSize,
	Width,
	Height,
	Depth);

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VolumetricLighting::Settings,
	ExteriorEnabled,
	ExteriorQuality,
	ExteriorCustomSize,
	InteriorEnabled,
	InteriorQuality,
	InteriorCustomSize);

VolumetricLighting::VolumetricLighting()
{
	CS_BIND_SETTINGS("VolumetricLighting", settings, ExteriorEnabled, ExteriorQuality, ExteriorCustomSize, InteriorEnabled, InteriorQuality,
		InteriorCustomSize);
}

void VolumetricLighting::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable_exteriors"), "Enable Volumetric Lighting in Exteriors"), settings.ExteriorEnabled);

	if (settings.ExteriorEnabled)
		DrawVolumetricLightingSettings(settings.ExteriorQuality, settings.ExteriorCustomSize, false);

	Util::Checkbox(T(TKEY("enable_interiors"), "Enable Volumetric Lighting in Interiors"), settings.InteriorEnabled);

	if (settings.InteriorEnabled)
		DrawVolumetricLightingSettings(settings.InteriorQuality, settings.InteriorCustomSize, true);
}

void VolumetricLighting::DrawVolumetricLightingSettings(CS::Setting<int32_t>& quality, CS::Setting<TextureSize>& customSize, const bool isInterior)
{
	auto& [Width, Height, Depth] = FetchCurrentSizeInUnits(isInterior);
	const char* qualityNames[] = {
		T(TKEY("quality_low"), "Low"),
		T(TKEY("quality_medium"), "Medium"),
		T(TKEY("quality_high"), "High"),
		T(TKEY("quality_custom"), "Custom")
	};

	Util::SliderInt(isInterior ? T(TKEY("interior_quality"), "Interior Quality") : T(TKEY("exterior_quality"), "Exterior Quality"), quality, 0,
		static_cast<uint8_t>(Quality::Count) - 1, qualityNames[std::clamp(quality.Get(), 0, static_cast<int32_t>(Quality::Count) - 1)], ImGuiSliderFlags_AlwaysClamp);

	const bool isCustomQuality = static_cast<Quality>(quality.Get()) == Quality::Custom;
	if (!isCustomQuality)
		ImGui::BeginDisabled();

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_width"), "Interior Width") : T(TKEY("exterior_width"), "Exterior Width"), &Width, 1, 20, FromUnits(Width, 32), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
		auto size = customSize.Get();
		size.Width = Width * 32;
		customSize = size;
	}

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_height"), "Interior Height") : T(TKEY("exterior_height"), "Exterior Height"), &Height, 1, 20, FromUnits(Height, 32), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
		auto size = customSize.Get();
		size.Height = Height * 32;
		customSize = size;
	}

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_depth"), "Interior Depth") : T(TKEY("exterior_depth"), "Exterior Depth"), &Depth, 1, 64, FromUnits(Depth, 10), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
		auto size = customSize.Get();
		size.Depth = Depth * 10;
		customSize = size;
	}

	if (!isCustomQuality)
		ImGui::EndDisabled();
}

inline const char* VolumetricLighting::FromUnits(const int32_t value, const int32_t unitScale)
{
	static std::string s;
	s = std::to_string(value * unitScale);
	return s.c_str();
}

VolumetricLighting::TextureSize& VolumetricLighting::FetchCurrentSizeInUnits(const bool interior)
{
	auto& size = interior ? interiorSizeInUnits : exteriorSizeInUnits;
	size = interior ? VolumeSizeFor(settings.InteriorQuality, settings.InteriorCustomSize) : VolumeSizeFor(settings.ExteriorQuality, settings.ExteriorCustomSize);

	size.Height /= 32;
	size.Width /= 32;
	size.Depth /= 10;

	return size;
}

void VolumetricLighting::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.ExteriorQuality = std::clamp(settings.ExteriorQuality.Get(), 0, static_cast<int32_t>(Quality::Count) - 1);
	settings.InteriorQuality = std::clamp(settings.InteriorQuality.Get(), 0, static_cast<int32_t>(Quality::Count) - 1);
	// Custom sizes are stored in texels, in whole 32/32/10 texel steps as the sliders offer them: the volume's passes run in groups of
	// 32x32, so other sizes would leave texels unwritten
	for (auto* setting : { &settings.ExteriorCustomSize, &settings.InteriorCustomSize }) {
		auto size = setting->Get();
		size.Width = std::clamp(size.Width, 32, 640) / 32 * 32;
		size.Height = std::clamp(size.Height, 32, 640) / 32 * 32;
		size.Depth = std::clamp(size.Depth, 10, 640) / 10 * 10;
		*setting = size;
	}
}

void VolumetricLighting::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VolumetricLighting::RestoreDefaultSettings()
{
	settings = {};
}

void VolumetricLighting::PostPostLoad()
{
	gVolumetricLightingSizeLow = reinterpret_cast<TextureSize*>(REL::RelocationID(527970, 414916).address());
	gVolumetricLightingSizeMedium = reinterpret_cast<TextureSize*>(REL::RelocationID(527973, 414919).address());
	gVolumetricLightingSizeHigh = reinterpret_cast<TextureSize*>(REL::RelocationID(527976, 414922).address());
	defaultSizeHigh = *gVolumetricLightingSizeHigh;
}

VolumetricLighting::TextureSize VolumetricLighting::VolumeSizeFor(const int32_t a_quality, const TextureSize& a_custom) const
{
	// The presets are the engine's.
	switch (static_cast<Quality>(a_quality)) {
	case Quality::Low:
		return *gVolumetricLightingSizeLow;
	case Quality::Medium:
		return *gVolumetricLightingSizeMedium;
	case Quality::Custom:
		return a_custom;
	default:
		return defaultSizeHigh;
	}
}

bool VolumetricLighting::NativeEnabled(bool a_interior, bool a_cellHasSun) const
{
	ThreadSide::ExpectGame("Volumetric Lighting's native on/off");
	return a_interior ? settings.InteriorEnabled.Adopted() && a_cellHasSun : settings.ExteriorEnabled.Adopted();
}

#undef I18N_KEY_PREFIX
