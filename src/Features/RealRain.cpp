#include "RealRain.h"

#include <DirectXTex.h>

#include "Effects11.h"
#include "Effects11/EffectManager.h"
#include "Effects11/SettingManager.h"
#include "LightLimitFix/Common.h"
#include "LinearLighting.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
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

	/** @brief Loads a raindrop normal map (RGB normal, A coverage) as a mipmapped BC7 texture named a_name. */
	RealRain::RaindropTexture LoadRaindropTexture(const std::filesystem::path& a_path, const char* a_name)
	{
		RealRain::RaindropTexture result;
		const auto fail = [&](std::string a_status) {
			logger::warn("[Real Rain] {}: {}", a_path.string(), a_status);
			result.status = std::move(a_status);
			return std::move(result);
		};

		// Most presets ship without enbraindrops.png, so a missing file is not worth a warning
		if (!std::filesystem::exists(a_path)) {
			logger::debug("[Real Rain] Raindrop texture not found: {}", a_path.string());
			result.status = std::format("Texture not found: {}", a_path.filename().string());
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

		logger::info("[Real Rain] Loaded raindrop texture: {} ({}x{}, BC7, {} mips)", a_path.string(), metadata.width, metadata.height, metadata.mipLevels);
		return result;
	}
}

#define I18N_KEY_PREFIX "feature.real_rain."

void RealRain::DrawSettings()
{
	if (!defaultRaindrops.status.empty())
		Util::Text::WrappedWarning("%s", defaultRaindrops.status.c_str());

	// The Effects 11 preset's [RAIN] keys replace Enable, Motion Stretch and Motion Transparency while it is active
	{
		const Util::LockedSection enbLock(IsManagedByENB(), T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));
		ImGui::Checkbox(T(TKEY("enable"), "Enable"), &settings.Enable);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_tooltip"), "Renders rain as refractive drops. With RTGI on, they reflect what surrounds the camera."));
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
	const WeatherRain weather = GetWeatherRain();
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

	D3D11_BLEND_DESC blendDesc{};
	blendDesc.RenderTarget[0].BlendEnable = TRUE;
	blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
	blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	if (FAILED(globals::d3d::device->CreateBlendState(&blendDesc, alphaBlendState.put()))) {
		logger::error("[Real Rain] Failed to create alpha blend state, refractive rain disabled");
		return;
	}
	Util::SetResourceName(alphaBlendState.get(), "RealRain::AlphaBlendState");

	// The copy flag never changes; without the buffer only the engine's own drops are drawn
	const uint32_t dropCopyFlag[4]{ 1, 0, 0, 0 };
	const D3D11_SUBRESOURCE_DATA dropCopyData{ dropCopyFlag, 0, 0 };
	D3D11_BUFFER_DESC dropCopyDesc{};
	dropCopyDesc.ByteWidth = sizeof(dropCopyFlag);
	dropCopyDesc.Usage = D3D11_USAGE_IMMUTABLE;
	dropCopyDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	if (SUCCEEDED(globals::d3d::device->CreateBuffer(&dropCopyDesc, &dropCopyData, dropCopyBuffer.put())))
		Util::SetResourceName(dropCopyBuffer.get(), "RealRain::DropCopyFlag");
	else
		logger::warn("[Real Rain] Failed to create the drop copy buffer, drawing the engine's drops only");

	// The shells are seen from inside, so neither face may be culled
	D3D11_RASTERIZER_DESC rasterizerDesc{};
	rasterizerDesc.FillMode = D3D11_FILL_SOLID;
	rasterizerDesc.CullMode = D3D11_CULL_NONE;
	rasterizerDesc.DepthClipEnable = TRUE;
	if (FAILED(globals::d3d::device->CreateRasterizerState(&rasterizerDesc, layersRasterizerState.put()))) {
		logger::error("[Real Rain] Failed to create rain shell rasterizer state, rain shells disabled");
		return;
	}
	Util::SetResourceName(layersRasterizerState.get(), "RealRain::LayersRasterizerState");

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	if (SUCCEEDED(globals::d3d::device->CreateSamplerState(&samplerDesc, curtainSampler.put())))
		Util::SetResourceName(curtainSampler.get(), "RealRain::CurtainSampler");
	else
		logger::warn("[Real Rain] Failed to create the curtain sampler, rain curtains disabled");

	D3D11_TEXTURE2D_DESC skyTableDesc{};
	skyTableDesc.Width = kSkyTableWidth;
	skyTableDesc.Height = kSkyTableHeight;
	skyTableDesc.MipLevels = 1;
	skyTableDesc.ArraySize = 1;
	skyTableDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	skyTableDesc.SampleDesc.Count = 1;
	skyTableDesc.Usage = D3D11_USAGE_DEFAULT;
	skyTableDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	try {
		skyTableTexture = std::make_unique<Texture2D>(skyTableDesc, "RealRain::DropSkyTable");
		skyTableTexture->CreateSRV(D3D11_SHADER_RESOURCE_VIEW_DESC{ .Format = skyTableDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
		skyTableTexture->CreateRTV(D3D11_RENDER_TARGET_VIEW_DESC{ .Format = skyTableDesc.Format, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } });
	} catch (const std::exception& e) {
		logger::warn("[Real Rain] Failed to create the drop sky table, rain shells and curtains disabled: {}", e.what());
		skyTableTexture = nullptr;
	}
}

void RealRain::LoadPresetRaindrops(const std::filesystem::path& a_presetPath)
{
	presetRaindrops = LoadRaindropTexture(a_presetPath / "enbraindrops.png", "RealRain::PresetRaindrops");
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

namespace
{
	/** @brief One weather's rain; 0 density without rain. */
	RealRain::WeatherRain GetRainOf(RE::TESWeather* a_weather)
	{
		if (!a_weather || !a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy) || !a_weather->precipitationData)
			return {};
		const float density = a_weather->precipitationData->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kParticleDensity).f;
		return {
			.density = std::isfinite(density) ? std::clamp(density, 0.0f, RealRain::kMaxWeatherDensity) : 1.0f,
			// Frequency 255 means no thunder or lightning
			.storm = static_cast<std::uint8_t>(a_weather->data.thunderLightningFrequency) != 255 ? 1.0f : 0.0f,
			.wind = a_weather->data.windSpeed / 255.0f
		};
	}
}

RealRain::WeatherRain RealRain::GetWeatherRain() const
{
	// No sky (interiors): settings apply unscaled
	const auto sky = globals::game::sky;
	if (!sky || !sky->currentWeather)
		return { .density = 1.0f };
	const WeatherRain current = GetRainOf(sky->currentWeather);
	const float share = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
	if (share >= 1.0f || !sky->lastWeather)
		return current;
	const WeatherRain previous = GetRainOf(sky->lastWeather);
	return { std::lerp(previous.density, current.density, share), std::lerp(previous.storm, current.storm, share), std::lerp(previous.wind, current.wind, share) };
}

RainModel::Wind RealRain::GetWind(float a_gustiness) const
{
	const auto sky = globals::game::sky;
	if (!sky)
		return {};
	// Sky::windAngle: counter-clockwise from +X, the direction the engine moves precipitation. Sky::windSpeed: the
	// weather's 0-1 wind, blended through transitions. Storms swing the direction (StormSwing)
	return RainModel::MakeWind(sky->windAngle, sky->windSpeed * kWindSpeedScale, a_gustiness, static_cast<float>(gusts.time));
}

void RealRain::UpdateGusts(const RainModel::Wind& a_wind, float a_gustiness)
{
	const float4& eye = GetRainCameraPosition();
	gusts.Update(a_wind, { .gustiness = a_gustiness,
							 .seconds = RE::BSTimer::GetSingleton()->delta,
							 .eye = { eye.x * kToMetres, eye.y * kToMetres },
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

	// Rate, visibility and density come from the settings in both modes (no Effects 11 counterpart). The weather's
	// precipitation density scales the rate, and thunder switches drop sizes to a thunderstorm's
	const WeatherRain weather = GetWeatherRain();
	// Gusts scale with the weather's wind. Without Gusts the rain still drifts with the steady wind, at no cost
	const float gustiness = !settings.Gusts ? 0.0f : settings.WindGusts * std::clamp((weather.wind - kCalmWind) / (kGustyWind - kCalmWind), 0.0f, 1.0f);
	const RainModel::Wind wind = GetWind(gustiness);
	UpdateGusts(wind, gustiness);
	MeasureCameraVelocity();
	// Effects 11 replaces the enable flag while it's active
	const bool enabled = (IsManagedByENB() ? SettingManager::GetSingleton().GetValue<bool>(EffectManager::GetSingleton().ids.enableRain) : settings.Enable) &&
	                     GetRaindropSRV() && alphaBlendState;
	// The motion history and the light list feed only the drawn rain. Off, they're skipped, and start afresh when it
	// draws again
	if (enabled)
		UpdateMotionHistory();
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
	SetSkyColors(data);
	if (enabled) {
		SelectRainLights(data, GetRainCameraPosition());
	} else {
		rainLights.Clear();
	}

	perFrameCache = data;
	return data;
}

namespace
{
	/** @brief Share of a cloud layer the weather shows, 0-1, blended through the transition. Needs a current weather. */
	float GetCloudLayerShare(const RE::Sky* a_sky, int a_layer)
	{
		const auto shown = [a_layer](const RE::TESWeather* a_weather) {
			return a_weather->cloudLayerDisabledBits & (1u << a_layer) ? 0.0f : 1.0f;
		};
		const float current = shown(a_sky->currentWeather);
		return a_sky->lastWeather ? std::lerp(shown(a_sky->lastWeather), current, std::clamp(a_sky->currentWeatherPct, 0.0f, 1.0f)) : current;
	}
}

void RealRain::SetSkyColors(PerFrame& a_data)
{
	a_data.SkyUpper = {};
	a_data.SkyHorizon = {};
	a_data.CloudColor = {};
	const auto* sky = globals::game::sky;
	if (!sky || sky->mode.get() != RE::Sky::Mode::kFull)
		return;
	const auto& linearLighting = globals::features::linearLighting;
	const auto upper = linearLighting.SRGBToWorking(sky->skyColor[(uint)RE::TESWeather::ColorTypes::kSkyUpper]);
	const auto horizon = linearLighting.SRGBToWorking(sky->skyColor[(uint)RE::TESWeather::ColorTypes::kHorizon]);
	a_data.SkyUpper = { upper.red, upper.green, upper.blue, 1.0f };
	a_data.SkyHorizon = { horizon.red, horizon.green, horizon.blue, 0.0f };

	// The cloud layers the vanilla sky draws: colours averaged by layer opacity, and the sky share they cover together
	const auto* clouds = sky->clouds;
	if (!clouds || !sky->currentWeather)
		return;
	RE::NiColor sum{};
	float weight = 0.0f;
	float clear = 1.0f;
	const int layers = std::min<int>(clouds->numLayers, RE::Clouds::kTotalLayers);
	for (int i = 0; i < layers; ++i) {
		// Layers the weather disables are only hidden: they keep their geometry, colour and alpha
		const float alpha = std::clamp(clouds->alphas[i], 0.0f, 1.0f) * GetCloudLayerShare(sky, i);
		if (!clouds->clouds[i] || alpha <= 0.0f)
			continue;
		sum.red += clouds->colors[i].red * alpha;
		sum.green += clouds->colors[i].green * alpha;
		sum.blue += clouds->colors[i].blue * alpha;
		weight += alpha;
		clear *= 1.0f - alpha;
	}
	if (weight <= 0.0f)
		return;
	const auto cloud = linearLighting.SRGBToWorking(RE::NiColor{ sum.red / weight, sum.green / weight, sum.blue / weight });
	a_data.CloudColor = { cloud.red, cloud.green, cloud.blue, 1.0f - clear };
}

void RealRain::SelectRainLights(PerFrame& a_data, const float4& a_eye)
{
	std::vector<RainModel::LightList::Candidate> candidates;

	const auto* smState = globals::game::smState;
	if (auto* shadowSceneNode = smState ? smState->shadowSceneNode[0] : nullptr) {
		// Engine data only, so the drops are lit with or without Light Limit Fix. Its extension data (inverse-square flag,
		// emitter size) overlays engine fields and is only read while it is loaded
		const bool lightLimitFix = globals::features::lightLimitFix.loaded;
		auto& effects11 = globals::features::effects11;
		const auto consider = [&](const RE::NiPointer<RE::BSLight>& a_entry) {
			auto* bsLight = a_entry.get();
			auto* niLight = bsLight ? bsLight->light.get() : nullptr;
			if (!niLight || bsLight->ambientLight || niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return;
			const bool shadowLight = bsLight->IsShadowLight();
			// Spotlights light a cone, which the drops' point falloff can't follow
			if (shadowLight && static_cast<RE::BSShadowLight*>(bsLight)->GetIsFrustumLight())
				return;

			// A shadow light's lodDimmer drops to zero past the shadow distance; the drops take it unshadowed at any distance
			float fade = niLight->GetLightRuntimeData().fade * (shadowLight ? 1.0f : bsLight->lodDimmer);
			float softening = kMinLightSoftening;
			if (lightLimitFix) {
				// Mirrors LightLimitFix::ProcessLight; 0.8 m^2 in game units mirrors LightLimitFix::ScaledUnitsSq
				const auto* ext = LLFCommon::RuntimeLightDataExt::Get(niLight);
				if (bsLight->pointLight && ext->flags.any(LightLimitFix::LightFlags::InverseSquare)) {
					constexpr float scaledUnitsSq = 0.8f * 70.0f * 70.0f;
					fade *= 4.0f;
					softening = std::max(softening, scaledUnitsSq * ext->size * ext->size * 0.5f);
				}
			}
			const auto working = globals::features::linearLighting.LightColorToWorking(niLight);
			float3 color{ working.red, working.green, working.blue };
			if (effects11.enableEffect)
				effects11.OverridePointLightColor(color);

			const auto& world = niLight->world.translate;
			const float3 offset{ world.x - a_eye.x, world.y - a_eye.y, world.z - a_eye.z };
			// Inverse-square irradiance at the camera: the drops it lights most are the ones nearest the eye
			const float rank = (color.x + color.y + color.z) * fade / (offset.x * offset.x + offset.y * offset.y + offset.z * offset.z + softening);
			if (rank > 1e-7f)
				candidates.push_back({ niLight, rank, float4{ world.x, world.y, world.z, softening }, float4{ color.x, color.y, color.z, fade } });
		};
		const auto& runtimeData = shadowSceneNode->GetRuntimeData();
		for (const auto& entry : runtimeData.activeLights)
			consider(entry);
		for (const auto& entry : runtimeData.activeShadowLights)
			consider(entry);
	}

	rainLights.Update(candidates, RE::BSTimer::GetSingleton()->realTimeDelta);
	std::array<DirectX::XMFLOAT4, kMaxRainLights> positions{}, colors{};
	a_data.LightCount = rainLights.Write(positions, colors);
	std::ranges::copy(positions, a_data.LightPosition);
	std::ranges::copy(colors, a_data.LightColor);
}

bool RealRain::IsRefractiveRainPass()
{
	auto state = globals::state;
	// Runs per draw, so use the cached buffer instead of re-reading settings. Only while our rain shaders are bound:
	// with shader replacement off, or ours still compiling, the engine's own shaders draw the rain, and they ignore the
	// drop copies' offsets and the refractive blend
	return state->currentPixelDescriptor == static_cast<uint32_t>(SIE::ShaderCache::ParticleShaderTechniques::EnvCubeRain) &&
	       perFrameCache.Enable && state->customVertexShader && state->customPixelShader;
}

bool RealRain::HasRecentRainCamera() const
{
	return hasRainCameraPosition && globals::state->frameCount - rainCameraFrame <= 1u;
}

const float4& RealRain::GetRainCameraPosition() const
{
	return HasRecentRainCamera() ? rainCameraPosition : globals::game::frameBufferCached.GetCameraPosAdjust();
}

void RealRain::MeasureCameraVelocity()
{
	// Once per frame. The shells are camera-centred, so they need the drops' motion relative to the camera
	const float4& position = GetRainCameraPosition();
	// The two sources can hold different cameras, so a switch between them starts the measurement afresh
	const bool fromRain = HasRecentRainCamera();
	if (fromRain != lastCameraFromRain)
		cameraMotion.Reset();
	lastCameraFromRain = fromRain;
	// The history from before a teleport belongs to another place
	if (!cameraMotion.Update({ position.x * kToMetres, position.y * kToMetres }, RE::BSTimer::GetSingleton()->realTimeDelta))
		motionHistory.Reset();
}

void RealRain::UpdateMotionHistory()
{
	// The shells take each drop's path relative to the camera from this history: how far the drops moved against the
	// camera since each sample (RainModel::MotionHistory)
	const auto* timer = RE::BSTimer::GetSingleton();
	const float realSeconds = timer->realTimeDelta;
	const float gameSeconds = timer->delta;
	if (!std::isfinite(realSeconds) || realSeconds <= 0.0f || !std::isfinite(gameSeconds))
		return;
	// Engine drift per real second, gust push per game second, camera step per frame: all displacements this frame
	const float2 wind = dropVelocity.w > 0.0f ? float2{ dropVelocity.x * realSeconds, dropVelocity.y * realSeconds } : float2{};
	const float2 travel{ wind.x + gusts.pushVelocity.x * kToUnits * gameSeconds - cameraMotion.step.x * kToUnits, wind.y + gusts.pushVelocity.y * kToUnits * gameSeconds - cameraMotion.step.y * kToUnits };
	motionHistory.Advance(travel, realSeconds);
}

void RealRain::MeasureDropVelocity(RE::BSRenderPass* a_pass)
{
	if (!dropVelocityChecker.IsNewFrame())
		return;
	// The per-frame buffer holds the world camera while the rain draws; elsewhere it may hold another camera, such as
	// the first-person arms camera
	rainCameraPosition = globals::game::frameBufferCached.GetCameraPosAdjust();
	hasRainCameraPosition = true;
	const uint32_t frame = globals::state->frameCount;
	rainCameraFrame = frame;
	const auto* property = a_pass ? netimmerse_cast<RE::BSParticleShaderProperty*>(a_pass->shaderProperty) : nullptr;
	auto* emitter = property ? property->particleEmitter : nullptr;
	// Only the engine's rain emitter, whose BSParticleShaderCubeEmitter layout we read
	static const std::uintptr_t rainVtable = RE::VTABLE_BSParticleShaderRainEmitter[0].address();
	// Velocity is measured only between consecutive rain draws: across a gap the offset's change belongs to many frames
	if (lastDriftFrame + 1u != frame)
		hasLastDriftOffset = false;
	lastDriftFrame = frame;
	if (!emitter || *reinterpret_cast<const std::uintptr_t*>(emitter) != rainVtable) {
		hasLastDriftOffset = false;
		dropVelocity = {};
		return;
	}
	const auto* cube = static_cast<const RE::BSParticleShaderCubeEmitter*>(emitter);
	// Wind drift only. compositeOffsetVector also includes the camera offset that holds the rain still in the world,
	// which would count the player's movement as wind
	const RE::NiPoint3 offset = cube->offsetVector;
	const float cubeSize = std::max(cube->cubeSize, 1.0f);
	rainCubeSize = cubeSize;
	// Fall at terminal velocity, ignoring the weather's rain speed, over the game-time step, so rain slows with Slow
	// Time and kill cams. Sideways drift comes from the engine. Velocities are per real second, for a real shutter
	static const float referenceFallSpeed = RainModel::ReferenceFallSpeed() * kToUnits;
	const auto* timer = RE::BSTimer::GetSingleton();
	const float seconds = timer->realTimeDelta;
	if (hasLastDriftOffset) {
		// The offset wraps over the cube: take the shortest step
		const auto step = [cubeSize](float a_now, float a_last) {
			const float d = std::fmod(a_now - a_last, cubeSize);
			if (d > 0.5f * cubeSize)
				return d - cubeSize;
			if (d < -0.5f * cubeSize)
				return d + cubeSize;
			return d;
		};
		const float3 travelled{ step(offset.x, lastDriftOffset.x), step(offset.y, lastDriftOffset.y), -referenceFallSpeed * timer->delta };
		fall = RainModel::AdvanceFall(fall, timer->delta, cubeSize * kToMetres);
		const float3 measured{ travelled.x / seconds, travelled.y / seconds, travelled.z / seconds };
		if (seconds > 0.0f && std::isfinite(measured.x) && std::isfinite(measured.y) && std::isfinite(measured.z)) {
			// Smoothed, so a hitch doesn't flash every streak to a new length
			const float blend = dropVelocity.w > 0.0f ? 0.25f : 1.0f;
			dropVelocity = float4{ std::lerp(dropVelocity.x, measured.x, blend), std::lerp(dropVelocity.y, measured.y, blend),
				std::lerp(dropVelocity.z, measured.z, blend), 1.0f };
		}
	}
	lastDriftOffset = offset;
	hasLastDriftOffset = true;
}

void RealRain::ModifyParticle(RE::BSRenderPass* a_pass)
{
	if (globals::state->currentPixelDescriptor != static_cast<uint32_t>(SIE::ShaderCache::ParticleShaderTechniques::EnvCubeRain))
		return;
	MeasureDropVelocity(a_pass);

	// The rain vertex shader reads Enable even when refraction is off this frame
	auto context = globals::d3d::context;
	ID3D11Buffer* cbs[] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->VSSetConstantBuffers(5, 2, cbs);
	if (!perFrameCache.Enable)
		return;

	ID3D11ShaderResourceView* srv = GetRaindropSRV();
	context->PSSetShaderResources(kRaindropTextureSlot, 1, &srv);
	// The drops light themselves from Physical Sky; restored after the draw by RestoreParticleResources
	if (!particleResourcesBound) {
		BindRainResources(particleResources);
		particleResourcesBound = true;
	}
}

void RealRain::DrawDropCopies()
{
	// The engine draws the rain volume once per frame; its buffers, shaders and states are still bound
	if (!dropCopyBuffer || !IsRefractiveRainPass() || !dropCopiesChecker.IsNewFrame())
		return;
	// DropDensity copies at RainModel::kReferenceRainRate, scaled by rain rate, never fewer than the engine's own
	const float copies = RainModel::VolumeCopies(static_cast<float>(settings.DropDensity), perFrameCache.RainRate);
	const UINT copyCount = static_cast<UINT>(std::clamp(std::lround(copies), 1l, static_cast<long>(kMaxDropDensity)));
	if (copyCount <= 1)
		return;
	auto context = globals::d3d::context;

	winrt::com_ptr<ID3D11Buffer> indexBuffer;
	DXGI_FORMAT indexFormat{};
	UINT indexOffset = 0;
	context->IAGetIndexBuffer(indexBuffer.put(), &indexFormat, &indexOffset);
	winrt::com_ptr<ID3D11Buffer> vertexBuffer;
	UINT vertexStride = 0, vertexOffset = 0;
	context->IAGetVertexBuffers(0, 1, vertexBuffer.put(), &vertexStride, &vertexOffset);
	if (!indexBuffer || !vertexBuffer || !vertexStride)
		return;
	D3D11_BUFFER_DESC indexDesc{}, vertexDesc{};
	indexBuffer->GetDesc(&indexDesc);
	vertexBuffer->GetDesc(&vertexDesc);
	// A drop is four vertices and six indices; never index past the vertices
	const UINT indexSize = indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2;
	const UINT bufferIndices = indexDesc.ByteWidth > indexOffset ? (indexDesc.ByteWidth - indexOffset) / indexSize : 0;
	const UINT drops = vertexDesc.ByteWidth > vertexOffset ? (vertexDesc.ByteWidth - vertexOffset) / vertexStride / 4 : 0;
	const UINT indexCount = std::min(bufferIndices, drops * 6);
	if (!indexCount)
		return;

	globals::profiler->BeginPass("RealRain::DropCopies");
	winrt::com_ptr<ID3D11Buffer> previousBuffer;
	context->VSGetConstantBuffers(kDropCopySlot, 1, previousBuffer.put());
	ID3D11Buffer* copyBuffer = dropCopyBuffer.get();
	context->VSSetConstantBuffers(kDropCopySlot, 1, &copyBuffer);
	context->DrawIndexedInstanced(indexCount, copyCount - 1, 0, 0, 0);
	ID3D11Buffer* restored = previousBuffer.get();
	context->VSSetConstantBuffers(kDropCopySlot, 1, &restored);
	globals::profiler->EndPass();
}

void RealRain::ParticleShaderHacks()
{
	auto state = globals::state;
	if (!state->currentShader || state->currentShader->shaderType.get() != RE::BSShader::Type::Particle)
		return;
	if (!IsRefractiveRainPass())
		return;

	float blendFactor[4] = { 0, 0, 0, 0 };
	globals::d3d::context->OMSetBlendState(alphaBlendState.get(), blendFactor, 0xFFFFFFFF);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
}
