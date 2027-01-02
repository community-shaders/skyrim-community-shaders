#include "RealRain.h"

#include <DirectXTex.h>

#include "Effects11.h"
#include "Effects11/EffectManager.h"
#include "Effects11/SettingManager.h"
#include "LinearLighting.h"
#include "RealRain/RealRainPasses.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "State.h"
#include "Utils/ColorSpace.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RealRain::Settings,
	Enable,
	MotionStretch,
	MotionTransparency,
	Layers,
	Gusts,
	Curtains,
	RainRate,
	RainVisibility,
	RainVisibilityFactor,
	RainContrast,
	DropDensity,
	ShellVisibility,
	ShellDensity,
	ShellQuality,
	WindGusts,
	WindSensitivity,
	CurtainAmount,
	CurtainStrength)

namespace
{
	// RainModel works in metres
	constexpr float kToMetres = Util::Units::GAME_UNIT_TO_M;
	constexpr float kToUnits = 1.0f / kToMetres;

	constexpr auto kDefaultRaindropsPath = L"Data\\Shaders\\RealRain\\Raindrops.png";

	/** @brief Any thread with WIC. RGB is the normal, A the coverage. */
	RealRain::RaindropTexture LoadRaindropTexture(const std::filesystem::path& a_path, const char* a_name)
	{
		RealRain::RaindropTexture result;
		const auto fail = [&](std::string a_status) {
			logger::warn("[Real Rain] {}: {}", Util::PathHelpers::ToUtf8(a_path), a_status);
			result.status = std::move(a_status);
			return std::move(result);
		};

		// Most presets ship without enbraindrops.png, so a missing file is not worth a warning
		std::error_code ec;
		if (!std::filesystem::exists(a_path, ec)) {
			logger::debug("[Real Rain] Raindrop texture not found: {}", Util::PathHelpers::ToUtf8(a_path));
			result.status = std::format("Texture not found: {}", Util::PathHelpers::ToUtf8(a_path.filename()));
			return result;
		}

		DirectX::ScratchImage image;
		HRESULT hr = DirectX::LoadFromWICFile(a_path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, image);
		if (FAILED(hr))
			return fail(std::format("Failed to load texture (invalid image, HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));

		// Fit the drop billboard to the texture's alpha coverage, which needs 8-bit RGBA texels
		DirectX::ScratchImage rgbaImage;
		const auto* source = image.GetImage(0, 0, 0);
		if (source->format != DXGI_FORMAT_R8G8B8A8_UNORM) {
			hr = DirectX::Convert(*source, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, rgbaImage);
			if (FAILED(hr))
				return fail(std::format("Failed to load texture (invalid image, HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));
			source = rgbaImage.GetImage(0, 0, 0);
		}
		result.footprint = RealRainTexture::GetFootprint({ source->pixels, source->slicePitch }, source->width, source->height, source->rowPitch);

		DirectX::ScratchImage mipImage;
		hr = DirectX::GenerateMipMaps(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DirectX::TEX_FILTER_DEFAULT, 0, mipImage);
		if (FAILED(hr))
			return fail(std::format("Failed to generate mipmaps (HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));

		DirectX::ScratchImage bc7Image;
		hr = DirectX::Compress(mipImage.GetImages(), mipImage.GetImageCount(), mipImage.GetMetadata(),
			DXGI_FORMAT_BC7_UNORM, DirectX::TEX_COMPRESS_BC7_QUICK, 1.0f, bc7Image);
		if (FAILED(hr))
			return fail(std::format("Failed to compress texture (HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));

		const auto& metadata = bc7Image.GetMetadata();
		winrt::com_ptr<ID3D11Texture2D> texture;
		hr = DirectX::CreateTexture(globals::d3d::device, bc7Image.GetImages(), bc7Image.GetImageCount(), metadata,
			reinterpret_cast<ID3D11Resource**>(texture.put()));
		if (FAILED(hr))
			return fail(std::format("Failed to create GPU texture (HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));
		Util::SetResourceName(texture.get(), a_name);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
			.Format = DXGI_FORMAT_BC7_UNORM,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = static_cast<UINT>(metadata.mipLevels) }
		};
		hr = globals::d3d::device->CreateShaderResourceView(texture.get(), &srvDesc, result.srv.put());
		if (FAILED(hr))
			return fail(std::format("Failed to create shader resource view (HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));
		Util::SetResourceName(result.srv.get(), "%s SRV", a_name);

		logger::info("[Real Rain] Loaded raindrop texture: {} ({}x{}, BC7, {} mips)", Util::PathHelpers::ToUtf8(a_path), metadata.width, metadata.height, metadata.mipLevels);
		return result;
	}
}

#define I18N_KEY_PREFIX "feature.real_rain."

void RealRain::DrawSettings()
{
	if (const auto reason = UnavailableReason(); !reason.empty())
		Util::Text::WrappedWarning("%s", reason.c_str());
	// The Effects 11 preset's [RAIN] keys replace Enable, Motion Stretch and Motion Transparency while it is active
	{
		const Util::LockedSection enbLock(IsManagedByENB(), T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));
		ImGui::Checkbox(T(TKEY("enable"), "Enable"), &settings.Enable);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_tooltip"), "Renders rain as refractive drops. With Dynamic Cubemaps on, they reflect its cubemap."));
		}
	}

	ImGui::SeparatorText(T(TKEY("section_rain"), "Rain"));
	ImGui::SliderFloat(T(TKEY("rain_rate"), "Rain Rate"), &settings.RainRate, kMinRainRate, kMaxRainRate, "%.1f mm/h", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_rate_tooltip"), "How hard it rains in the weather's ordinary rain: 1 mm/h is drizzle, 25 mm/h heavy rain, 50 mm/h and up a downpour.\nThe weather scales it by its precipitation density, so storms rain about twice as hard, and thunderstorms get bigger drops.\nSets the drop sizes and how many drops fall. Scene settings can give each weather its own rate."));
	}
	ImGui::SliderFloat(T(TKEY("wind_sensitivity"), "Wind Sensitivity"), &settings.WindSensitivity, kMinWindSensitivity, kMaxWindSensitivity, "x%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_sensitivity_tooltip"), "How far the wind drives the rain sideways, gusts included. Higher slants the rain more in the same wind."));
	}

	ImGui::SeparatorText(T(TKEY("section_drops"), "Drops"));
	{
		const Util::LockedSection enbLock(IsManagedByENB(), T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));
		ImGui::SliderFloat(T(TKEY("motion_stretch"), "Motion Stretch"), &settings.MotionStretch, kMinMotionStretch, kMaxMotionStretch, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("motion_stretch_tooltip"), "How long the exposure each drop streaks over is.\nLow values give round drops, higher values longer streaks."));
		}
		ImGui::SliderFloat(T(TKEY("motion_transparency"), "Motion Transparency"), &settings.MotionTransparency, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("motion_transparency_tooltip"), "Fades the drops; higher values make rain more transparent."));
		}
	}
	ImGui::SliderFloat(T(TKEY("rain_visibility"), "Rain Visibility"), &settings.RainVisibility, kMinVisibility, kMaxRainVisibility, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_visibility_tooltip"), "How visible each nearby drop is. 1 is physical: a drop covers so little of each pixel it crosses that it barely shows.\nDaylight needs more than night, since drops show far less against a lit backdrop: set it per time of day in Scene Manager."));
	}
	ImGui::SliderFloat(T(TKEY("rain_visibility_factor"), "Rain Visibility Factor"), &settings.RainVisibilityFactor, kMinRainVisibilityFactor, kMaxRainVisibilityFactor, "x%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_visibility_factor_tooltip"), "Multiplies Rain Visibility at every time of day, keeping the balance between day and night."));
	}
	ImGui::SliderFloat(T(TKEY("rain_contrast"), "Rain Contrast"), &settings.RainContrast, kMinRainContrast, kMaxRainContrast, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_contrast_tooltip"), "Each drop shows the ground through its middle and the sky around its edge. Higher pushes the two apart,\nso drops show against a flat sky as faint dark streaks. 1 is physical."));
	}
	ImGui::SliderInt(T(TKEY("drop_density"), "Drop Density"), &settings.DropDensity, 1, kMaxDropDensity, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("drop_density_tooltip"), "How many times the game's nearby drops are drawn in heavy rain; lighter rain draws fewer.\n1 keeps the game's own drop count. Each extra copy costs a little GPU time."));
	}

	ImGui::SeparatorText(T(TKEY("section_gusts"), "Wind Gusts"));
	ImGui::Checkbox(T(TKEY("gusts"), "Enable Gusts"), &settings.Gusts);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("gusts_tooltip"), "Gusts gather the rain into sheets: when one passes, the rain bursts heavier and is driven sideways,\nthen eases into a lull before returning to normal. Storms gust hard, steady rain barely at all. Costs some GPU time."));
	}
	{
		const Util::DisableGuard disableGusts(!settings.Gusts);
		ImGui::SliderFloat(T(TKEY("wind_gusts"), "Gust Strength"), &settings.WindGusts, 0.0f, kMaxWindGusts, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("wind_gusts_tooltip"), "How strongly the gusts gather and drive the rain. The weather's wind scales it."));
		}
		ImGui::Checkbox(T(TKEY("curtains"), "Rain Curtains"), &settings.Curtains);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("curtains_tooltip"), "Curtains of rain that gusts sweep across the land in the distance, hanging from the clouds.\nOnly in thunderstorms' downpours."));
		}
		{
			const Util::DisableGuard disableCurtains(!settings.Curtains);
			ImGui::SliderFloat(T(TKEY("curtain_amount"), "Curtain Amount"), &settings.CurtainAmount, kMinCurtainAmount, kMaxCurtainAmount, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("curtain_amount_tooltip"), "How many of the gusts gather into curtains. 1 is the default, a few distinct curtains in view."));
			}
			ImGui::SliderFloat(T(TKEY("curtain_strength"), "Curtain Strength"), &settings.CurtainStrength, kMinCurtainStrength, kMaxCurtainStrength, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("curtain_strength_tooltip"), "How dense each curtain is: how many times the weather's rain gathers in its core.\nHigh values give solid, dark curtains."));
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("section_shells"), "Rain Shells"));
	ImGui::Checkbox(T(TKEY("layers"), "Enable Shells (Intensive)"), &settings.Layers);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("layers_tooltip"), "Fills the air with the drops real rain holds, which the game's rain is far too sparse to show:\nfaint streaks nearby and a grey veil further out.\nCosts noticeable GPU time, most at high resolutions."));
	}
	{
		const Util::DisableGuard disableShells(!settings.Layers);
		ImGui::SliderFloat(T(TKEY("shell_visibility"), "Shell Visibility"), &settings.ShellVisibility, kMinVisibility, kMaxShellVisibility, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shell_visibility_tooltip"), "How visible each streak in the rain shells is. 1 is physical.\nLike Rain Visibility, it wants more by day than at night: set it per time of day in Scene Manager."));
		}
		ImGui::SliderFloat(T(TKEY("shell_density"), "Shell Density"), &settings.ShellDensity, kMinShellDensity, kMaxShellDensity, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shell_density_tooltip"), "Share of real rain's drops the rain shells draw. Lower is sparser and less grainy."));
		}
		const char* qualityNames[]{ T(TKEY("shell_quality_low"), "Low"), T(TKEY("shell_quality_medium"), "Medium"), T(TKEY("shell_quality_high"), "High") };
		ImGui::Combo(T(TKEY("shell_quality"), "Shell Quality"), &settings.ShellQuality, qualityNames, static_cast<int>(std::size(qualityNames)));
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shell_quality_tooltip"), "How many streaks the rain shells draw in each pixel before the rest blend into an even haze.\nLower is faster, with fewer distinct streaks and more haze."));
		}
	}
}

void RealRain::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	const WeatherRain& weather = weatherRain;
	const PerFrame& data = perFrameCache;
	const auto metresPerSecond = [](float a_x, float a_y) { return std::hypot(a_x, a_y) * Util::Units::GAME_UNIT_TO_M; };
	ImGui::Text(T(TKEY("debug_weather_density"), "Weather precipitation density: %.2f"), weather.density);
	ImGui::Text(T(TKEY("debug_storminess"), "Storminess: %.2f"), weather.storm);
	ImGui::Text(T(TKEY("debug_weather_wind"), "Weather wind: %.2f"), weather.wind);
	ImGui::Text(T(TKEY("debug_gust_strength"), "Gust strength: %.2f"), data.Gust.w);
	ImGui::Text(T(TKEY("debug_wind_direction"), "Wind direction: %.0f deg"), DirectX::XMConvertToDegrees(std::atan2(data.Wind.y, data.Wind.x)));
	ImGui::Text(T(TKEY("debug_wind_speed"), "Wind speed: %.1f m/s"), data.Wind.z);
	ImGui::Text(T(TKEY("debug_camera_gust"), "Gust at camera: %.2f"), data.Wind.w);
	ImGui::Text(T(TKEY("debug_engine_drift"), "Engine rain drift: %.1f m/s"), metresPerSecond(data.DropVelocity.x, data.DropVelocity.y));
	ImGui::Text(T(TKEY("debug_gust_push"), "Added drift: %.1f m/s"), metresPerSecond(data.GustPush.z, data.GustPush.w));
	ImGui::Text(T(TKEY("debug_camera_speed"), "Camera speed the shells see: %.1f m/s"), metresPerSecond(data.CameraVelocity.x, data.CameraVelocity.y));
	ImGui::Text(T(TKEY("debug_rain_rate"), "Rain rate: %.1f mm/h"), data.RainRate);
	ImGui::Text(T(TKEY("debug_rain_visibility"), "Rain visibility: %.1f"), data.RainVisibility);
}

std::string RealRain::UnavailableReason() const
{
	return defaultRaindrops.status;
}

#undef I18N_KEY_PREFIX

void RealRain::LoadSettings(json& o_json)
{
	settings = o_json;
	// Out-of-range values are clamped; malformed ones (NaN included) fall back to the default
	const Settings defaults{};
	const auto clampOr = [](float a_value, float a_min, float a_max, float a_default) {
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	};
	settings.MotionStretch = clampOr(settings.MotionStretch, kMinMotionStretch, kMaxMotionStretch, defaults.MotionStretch);
	settings.MotionTransparency = clampOr(settings.MotionTransparency, 0.0f, 1.0f, defaults.MotionTransparency);
	settings.RainRate = clampOr(settings.RainRate, kMinRainRate, kMaxRainRate, defaults.RainRate);
	settings.RainVisibility = clampOr(settings.RainVisibility, kMinVisibility, kMaxRainVisibility, defaults.RainVisibility);
	settings.ShellVisibility = clampOr(settings.ShellVisibility, kMinVisibility, kMaxShellVisibility, defaults.ShellVisibility);
	settings.CurtainAmount = clampOr(settings.CurtainAmount, kMinCurtainAmount, kMaxCurtainAmount, defaults.CurtainAmount);
	settings.CurtainStrength = clampOr(settings.CurtainStrength, kMinCurtainStrength, kMaxCurtainStrength, defaults.CurtainStrength);
	settings.ShellDensity = clampOr(settings.ShellDensity, kMinShellDensity, kMaxShellDensity, defaults.ShellDensity);
	settings.RainVisibilityFactor = clampOr(settings.RainVisibilityFactor, kMinRainVisibilityFactor, kMaxRainVisibilityFactor, defaults.RainVisibilityFactor);
	settings.RainContrast = clampOr(settings.RainContrast, kMinRainContrast, kMaxRainContrast, defaults.RainContrast);
	settings.DropDensity = std::clamp(settings.DropDensity, 1, kMaxDropDensity);
	settings.ShellQuality = std::clamp(settings.ShellQuality, 0, 2);
	settings.WindGusts = clampOr(settings.WindGusts, 0.0f, kMaxWindGusts, defaults.WindGusts);
	settings.WindSensitivity = clampOr(settings.WindSensitivity, kMinWindSensitivity, kMaxWindSensitivity, defaults.WindSensitivity);
}

void RealRain::SaveSettings(json& o_json)
{
	o_json = settings;
}

void RealRain::RestoreDefaultSettings()
{
	settings = {};
}

void RealRain::SetupResources()
{
	defaultRaindrops = LoadRaindropTexture(kDefaultRaindropsPath, "RealRain::DefaultRaindrops");

	RealRainPasses::Get().Setup();
}

void RealRain::LoadPresetRaindrops(const std::filesystem::path& a_presetPath)
{
	presetRaindropsRead.Start(Util::MenuFiles(), [path = a_presetPath / "enbraindrops.png"] {
		return LoadRaindropTexture(path, "RealRain::PresetRaindrops");
	});
}

bool RealRain::IsManagedByENB() const
{
	const auto& effects11 = globals::features::effects11;
	return effects11.loaded && effects11.enableEffect;
}

ID3D11ShaderResourceView* RealRain::GetRaindropSRV() const
{
	if (IsManagedByENB() && presetRaindrops.srv)
		return presetRaindrops.srv.get();
	return defaultRaindrops.srv.get();
}

RainModel::Wind RealRain::GetWind(const FrameInputs& a_inputs, float a_gustiness) const
{
	if (!a_inputs.wind)
		return {};
	// Sky::windAngle: counter-clockwise from +X, the direction the engine moves precipitation. Sky::windSpeed: the
	// weather's 0-1 wind, blended through transitions. Storms swing the direction (StormSwing)
	return RainModel::MakeWind(a_inputs.windAngle, a_inputs.windSpeed * kWindSpeedScale, a_gustiness, static_cast<float>(gusts.time));
}

void RealRain::UpdateGusts(const FrameInputs& a_inputs, const RainModel::Wind& a_wind, float a_gustiness)
{
	gusts.Update(a_wind, { .gustiness = a_gustiness,
							 .seconds = a_inputs.gameSeconds,
							 .eye = { a_inputs.eye.x * kToMetres, a_inputs.eye.y * kToMetres },
							 .engineDrift = dropVelocity.w > 0.0f ? std::sqrt(dropVelocity.x * dropVelocity.x + dropVelocity.y * dropVelocity.y) * kToMetres : 0.0f,
							 .windSensitivity = settings.WindSensitivity,
							 .volumeSize = rainCubeSize * kToMetres });
}

RealRain::PerFrame RealRain::GetCommonBufferData()
{
	// Effects 11 resolves its active state and time of day on first use each frame
	auto& effects11 = globals::features::effects11;
	if (effects11.loaded)
		effects11.CheckCommonData();

	if (!perFrameCacheChecker.IsNewFrame())
		return perFrameCache;

	if (auto raindrops = presetRaindropsRead.Take())
		presetRaindrops = std::move(*raindrops);

	// Rate, visibility and density come from the settings in both modes (no Effects 11 counterpart). The weather's
	// precipitation density scales the rate, and thunder switches drop sizes to a thunderstorm's
	const FrameInputs inputs = SnapshotInputs();
	const WeatherRain& weather = weatherRain = inputs.weather;
	frameSeconds = inputs.realSeconds;
	// Gusts scale with the weather's wind. Without Gusts the rain still drifts with the steady wind, at no cost
	const float gustiness = !settings.Gusts ? 0.0f : settings.WindGusts * std::clamp((weather.wind - kCalmWind) / (kGustyWind - kCalmWind), 0.0f, 1.0f);
	const RainModel::Wind wind = GetWind(inputs, gustiness);
	UpdateGusts(inputs, wind, gustiness);
	MeasureCameraVelocity(inputs);
	// Effects 11 replaces the enable flag while it's active
	const bool enabled = (IsManagedByENB() ? SettingManager::GetSingleton().GetValue<bool>(EffectManager::GetSingleton().ids.enableRain) : settings.Enable) &&
	                     GetRaindropSRV();
	// The motion history and the light list feed only the drawn rain. Off, they're skipped, and start afresh when it
	// draws again
	const bool drawn = enabled && inputs.raining;
	if (drawn && settings.Layers)
		UpdateMotionHistory(inputs);
	else
		motionHistory.Reset();
	PerFrame data{
		.Enable = settings.Enable,
		.MotionStretch = settings.MotionStretch,
		.MotionTransparency = settings.MotionTransparency,
		.RainVisibility = settings.RainVisibility * settings.RainVisibilityFactor,
		.ShellVisibility = settings.ShellVisibility,
		.RainRate = std::clamp(settings.RainRate * weather.density, kMinRainRate, kMaxRainRate),
		.ShellDensity = settings.ShellDensity,
		.Storminess = weather.storm,
		.CurtainChance = kCurtainChance * settings.CurtainAmount,
		.Gust = float4{ static_cast<float>(gusts.drift[0]), static_cast<float>(gusts.drift[1]), static_cast<float>(gusts.time), gustiness },
		.Wind = float4{ wind.direction.x, wind.direction.y, wind.speed, gusts.atCamera },
		.GustPush = float4{ static_cast<float>(gusts.push[0]) * kToUnits, static_cast<float>(gusts.push[1]) * kToUnits, gusts.pushVelocity.x * kToUnits, gusts.pushVelocity.y * kToUnits },
		.WindSwing = float4{ wind.mean.x, wind.mean.y, wind.veer, 0.0f },
		.CameraVelocity = float4{ cameraMotion.velocity.x * kToUnits, cameraMotion.velocity.y * kToUnits, 0.0f, 0.0f },
		.MotionHistory = float4{ motionHistory.Age(), RainModel::MotionHistory::kRate, static_cast<float>(motionHistory.Count()), 0.0f },
		.ShellOverlap = static_cast<float>(settings.ShellQuality + 1),
		.RainContrast = settings.RainContrast
	};

	if (IsManagedByENB()) {
		auto& settingManager = SettingManager::GetSingleton();
		data.MotionStretch = settingManager.GetInterpolatedTimeOfDayValue("MotionStretch", "RAIN");
		data.MotionTransparency = settingManager.GetInterpolatedTimeOfDayValue("MotionTransparency", "RAIN");
	}
	data.Enable = enabled;
	const auto& footprint = IsManagedByENB() && presetRaindrops.srv ? presetRaindrops.footprint : defaultRaindrops.footprint;
	data.TextureBounds = float4{ footprint.uvBounds[0], footprint.uvBounds[1], footprint.uvBounds[2], footprint.uvBounds[3] };
	data.TextureRadiusScale = float2{ footprint.radiusScale[0], footprint.radiusScale[1] };
	data.DropVelocity = dropVelocity;
	data.FallPhase = static_cast<float>(fall) * kToUnits;
	// Curtains hang only from a thunderstorm's downpour; the weather blend fades them through transitions
	data.CurtainStrength = settings.CurtainStrength * weather.storm;
	const auto sizes = RainModel::GetSizeClasses(data.RainRate, data.Storminess);
	std::ranges::copy(sizes.classes, data.ShellClasses);
	data.ShellRain = float4{ sizes.slope, sizes.crossSection, 0.0f, 0.0f };
	SetSkyColors(data, inputs.sky);
	if (drawn) {
		SelectRainLights(data, inputs);
	} else {
		rainLights.Clear();
	}

	perFrameCache = data;
	return data;
}

void RealRain::SetSkyColors(PerFrame& a_data, const SkyColors& a_sky)
{
	a_data.SkyUpper = float4{};
	a_data.SkyHorizon = float4{};
	a_data.CloudColor = float4{};
	if (!a_sky.full)
		return;
	const auto& linearLighting = globals::features::linearLighting;
	const auto upper = linearLighting.SRGBToWorking(a_sky.upper);
	const auto horizon = linearLighting.SRGBToWorking(a_sky.horizon);
	a_data.SkyUpper = float4{ upper.red, upper.green, upper.blue, 1.0f };
	a_data.SkyHorizon = float4{ horizon.red, horizon.green, horizon.blue, 0.0f };
	if (a_sky.cloudCover <= 0.0f)
		return;
	const auto cloud = linearLighting.SRGBToWorking(a_sky.cloud);
	a_data.CloudColor = float4{ cloud.red, cloud.green, cloud.blue, a_sky.cloudCover };
}

void RealRain::SelectRainLights(PerFrame& a_data, const FrameInputs& a_inputs)
{
	std::vector<RainModel::LightList::Candidate> candidates;

	auto& effects11 = globals::features::effects11;
	const auto consider = [&](const RainLight& a_light) {
		// Mirrors LinearLighting::LightColorToWorking, which needs the light itself.
		const auto& linearLighting = globals::features::linearLighting;
		auto working = a_light.diffuse;
		if (!a_light.linear)
			working = linearLighting.SRGBToWorking(working);
		else if (linearLighting.IsACEScgActive())
			Util::ColorSpace::SRGBGamutToAP1(&working.red);
		float3 color{ working.red, working.green, working.blue };
		if (effects11.enableEffect)
			effects11.OverridePointLightColor(color);
		const auto& world = a_light.position;
		// Inverse-square irradiance at the camera: the drops it lights most are the ones nearest the eye
		const float rank = (color.x + color.y + color.z) * a_light.fade / (world.GetSquaredDistance(a_inputs.eye) + a_light.softening);
		if (rank > 1e-7f)
			candidates.push_back({ reinterpret_cast<const void*>(a_light.key), rank, float4{ world.x, world.y, world.z, a_light.softening }, float4{ color.x, color.y, color.z, a_light.fade } });
	};
	for (const auto& light : a_inputs.lights)
		consider(light);

	rainLights.Update(candidates, a_inputs.realSeconds);
	std::array<DirectX::XMFLOAT4, kMaxRainLights> positions{}, colors{};
	a_data.LightCount = rainLights.Write(positions, colors);
	std::ranges::copy(positions, a_data.LightPosition);
	std::ranges::copy(colors, a_data.LightColor);
}

void RealRain::MeasureCameraVelocity(const FrameInputs& a_inputs)
{
	// Once per frame. The shells are camera-centred, so they need the drops' motion relative to the camera
	if (a_inputs.cameraCut)
		cameraMotion.Reset();
	// The history from before a teleport belongs to another place
	if (!cameraMotion.Update({ a_inputs.eye.x * kToMetres, a_inputs.eye.y * kToMetres }, a_inputs.realSeconds))
		motionHistory.Reset();
}

void RealRain::UpdateMotionHistory(const FrameInputs& a_inputs)
{
	// The shells take each drop's path relative to the camera from this history: how far the drops moved against the
	// camera since each sample (RainModel::MotionHistory)
	const float realSeconds = a_inputs.realSeconds;
	const float gameSeconds = a_inputs.gameSeconds;
	if (!std::isfinite(realSeconds) || realSeconds <= 0.0f || !std::isfinite(gameSeconds))
		return;
	// Engine drift per real second, gust push per game second, camera step per frame: all displacements this frame
	const float2 wind = dropVelocity.w > 0.0f ? float2{ dropVelocity.x * realSeconds, dropVelocity.y * realSeconds } : float2{};
	const float2 travel{ wind.x + (gusts.pushVelocity.x * gameSeconds - cameraMotion.step.x) * kToUnits, wind.y + (gusts.pushVelocity.y * gameSeconds - cameraMotion.step.y) * kToUnits };
	motionHistory.Advance(travel, realSeconds);
}

std::span<const DirectX::XMFLOAT4> RealRain::BuildDriftTable()
{
	const auto& frame = perFrameCache;
	motionHistory.FillDriftTable({ frame.DropVelocity.x + frame.GustPush.z - frame.CameraVelocity.x, frame.DropVelocity.y + frame.GustPush.w - frame.CameraVelocity.y }, driftTable);
	return driftTable;
}

void RealRain::Prepass()
{
	RealRainPasses::Get().Prepass();
}

std::uint32_t RealRain::GetDropCopies() const
{
	// DropDensity copies at RainModel::kReferenceRainRate, scaled by rain rate, never fewer than the engine's own
	const float copies = RainModel::VolumeCopies(static_cast<float>(settings.DropDensity), perFrameCache.RainRate);
	return static_cast<std::uint32_t>(std::clamp(std::lround(copies), 1l, static_cast<long>(kMaxDropDensity)));
}
