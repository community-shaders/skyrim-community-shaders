#include "RainRefraction.h"

#include <DirectXTex.h>

#include "Effects11.h"
#include "Effects11/EffectManager.h"
#include "Effects11/SettingManager.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "SkySync.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RainRefraction::Settings,
	Enable,
	MotionStretch,
	MotionTransparency,
	Layers,
	RainRate,
	RainVisibilityDay,
	RainVisibilityNight,
	DropDensity,
	ShellVisibility,
	ShellDensity)

namespace
{
	constexpr auto kDefaultRaindropsPath = L"Data\\Shaders\\RainRefraction\\Raindrops.png";

	/** @brief Loads a raindrop normal map (RGB normal, A coverage) as a mipmapped BC7 texture named a_name. */
	RainRefraction::RaindropTexture LoadRaindropTexture(const std::filesystem::path& a_path, const char* a_name)
	{
		RainRefraction::RaindropTexture result;
		const auto fail = [&](std::string a_status) {
			logger::warn("[Rain Refraction] {}: {}", a_path.string(), a_status);
			result.status = std::move(a_status);
			return std::move(result);
		};

		// Most presets ship without enbraindrops.png, so a missing file is not worth a warning
		if (!std::filesystem::exists(a_path)) {
			logger::debug("[Rain Refraction] Raindrop texture not found: {}", a_path.string());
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
		result.footprint = RainRefractionTexture::GetFootprint({ source->pixels, source->slicePitch }, source->width, source->height, source->rowPitch);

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

		logger::info("[Rain Refraction] Loaded raindrop texture: {} ({}x{}, BC7, {} mips)", a_path.string(), metadata.width, metadata.height, metadata.mipLevels);
		return result;
	}
}

#define I18N_KEY_PREFIX "feature.rain_refraction."

void RainRefraction::DrawSettings()
{
	if (!defaultRaindrops.status.empty())
		Util::Text::WrappedWarning("%s", defaultRaindrops.status.c_str());

	{
		// The Effects 11 preset's [RAIN] keys replace these three while it is active
		const Util::LockedSection enbLock(IsManagedByENB(),
			T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));

		ImGui::Checkbox(T(TKEY("enable"), "Enable"), &settings.Enable);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_tooltip"), "Renders rain as refractive drops. Requires Dynamic Cubemaps."));
		}
		ImGui::SliderFloat(T(TKEY("motion_stretch"), "Motion Stretch"), &settings.MotionStretch, kMinMotionStretch, kMaxMotionStretch, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("motion_stretch_tooltip"), "How long the exposure each drop streaks over is.\nLow values give round drops, higher values longer streaks."));
		}
		ImGui::SliderFloat(T(TKEY("motion_transparency"), "Motion Transparency"), &settings.MotionTransparency, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("motion_transparency_tooltip"), "Fades the drops; higher values make rain more transparent."));
		}
	}

	ImGui::SliderFloat(T(TKEY("rain_rate"), "Rain Rate"), &settings.RainRate, kMinRainRate, kMaxRainRate, "%.1f mm/h", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_rate_tooltip"), "How hard it rains: 1 mm/h is drizzle, 25 mm/h heavy rain, 50 mm/h and up a downpour.\nSets the drop sizes and how many drops fall. Scene settings can give each weather its own rate."));
	}
	ImGui::SliderFloat(T(TKEY("rain_visibility_day"), "Rain Visibility (Day)"), &settings.RainVisibilityDay, kMinVisibility, kMaxRainVisibility, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_visibility_day_tooltip"), "How visible each nearby drop is while the sun is up. 1 is physical: a drop covers so little of each pixel it crosses that it barely shows.\nDaylight needs more than night, since drops show far less against a lit backdrop."));
	}
	ImGui::SliderFloat(T(TKEY("rain_visibility_night"), "Rain Visibility (Night)"), &settings.RainVisibilityNight, kMinVisibility, kMaxRainVisibility, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_visibility_night_tooltip"), "How visible each nearby drop is while the sun is down. Dawn and dusk blend between the two as the sun crosses the horizon."));
	}
	ImGui::SliderInt(T(TKEY("drop_density"), "Drop Density"), &settings.DropDensity, 1, kMaxDropDensity, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("drop_density_tooltip"), "How many times the game's nearby drops are drawn in heavy rain; lighter rain draws fewer.\n1 keeps the game's own drop count. Each extra copy costs a little GPU time."));
	}

	ImGui::Checkbox(T(TKEY("layers"), "Rain Shells"), &settings.Layers);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("layers_tooltip"), "Fills the air with the drops real rain holds, which the game's rain is far too sparse to show:\nfaint streaks nearby and a grey veil further out."));
	}
	{
		const Util::DisableGuard disableShells(!settings.Layers);
		ImGui::SliderFloat(T(TKEY("shell_visibility"), "Shell Visibility"), &settings.ShellVisibility, kMinVisibility, kMaxVisibility, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shell_visibility_tooltip"), "How visible each streak in the rain shells is. 1 is physical."));
		}
		ImGui::SliderFloat(T(TKEY("shell_density"), "Shell Density"), &settings.ShellDensity, kMinShellDensity, kMaxShellDensity, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shell_density_tooltip"), "Share of real rain's drops the rain shells draw. Lower is sparser and less grainy."));
		}
	}
}

#undef I18N_KEY_PREFIX

void RainRefraction::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.MotionStretch = std::clamp(settings.MotionStretch, kMinMotionStretch, kMaxMotionStretch);
	settings.MotionTransparency = std::clamp(settings.MotionTransparency, 0.0f, 1.0f);
	// Malformed values (NaN included) fall back to the default
	const Settings defaults{};
	const auto clampOr = [](float a_value, float a_min, float a_max, float a_default) {
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	};
	settings.RainRate = clampOr(settings.RainRate, kMinRainRate, kMaxRainRate, defaults.RainRate);
	settings.RainVisibilityDay = clampOr(settings.RainVisibilityDay, kMinVisibility, kMaxRainVisibility, defaults.RainVisibilityDay);
	settings.RainVisibilityNight = clampOr(settings.RainVisibilityNight, kMinVisibility, kMaxRainVisibility, defaults.RainVisibilityNight);
	settings.ShellVisibility = clampOr(settings.ShellVisibility, kMinVisibility, kMaxVisibility, defaults.ShellVisibility);
	settings.ShellDensity = clampOr(settings.ShellDensity, kMinShellDensity, kMaxShellDensity, defaults.ShellDensity);
	settings.DropDensity = std::clamp(settings.DropDensity, 1, kMaxDropDensity);
}

void RainRefraction::SaveSettings(json& o_json)
{
	o_json = settings;
}

void RainRefraction::RestoreDefaultSettings()
{
	settings = {};
}

void RainRefraction::SetupResources()
{
	defaultRaindrops = LoadRaindropTexture(kDefaultRaindropsPath, "RainRefraction::DefaultRaindrops");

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
		logger::error("[Rain Refraction] Failed to create alpha blend state, refractive rain disabled");
		return;
	}
	Util::SetResourceName(alphaBlendState.get(), "RainRefraction::AlphaBlendState");

	// The copy flag never changes; without the buffer only the engine's own drops are drawn
	const uint32_t dropCopyFlag[4]{ 1, 0, 0, 0 };
	const D3D11_SUBRESOURCE_DATA dropCopyData{ dropCopyFlag, 0, 0 };
	D3D11_BUFFER_DESC dropCopyDesc{};
	dropCopyDesc.ByteWidth = sizeof(dropCopyFlag);
	dropCopyDesc.Usage = D3D11_USAGE_IMMUTABLE;
	dropCopyDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	if (SUCCEEDED(globals::d3d::device->CreateBuffer(&dropCopyDesc, &dropCopyData, dropCopyBuffer.put())))
		Util::SetResourceName(dropCopyBuffer.get(), "RainRefraction::DropCopyFlag");
	else
		logger::warn("[Rain Refraction] Failed to create the drop copy buffer, drawing the engine's drops only");

	// The shells are seen from inside, so neither face may be culled
	D3D11_RASTERIZER_DESC rasterizerDesc{};
	rasterizerDesc.FillMode = D3D11_FILL_SOLID;
	rasterizerDesc.CullMode = D3D11_CULL_NONE;
	rasterizerDesc.DepthClipEnable = TRUE;
	if (FAILED(globals::d3d::device->CreateRasterizerState(&rasterizerDesc, layersRasterizerState.put()))) {
		logger::error("[Rain Refraction] Failed to create rain shell rasterizer state, rain shells disabled");
		return;
	}
	Util::SetResourceName(layersRasterizerState.get(), "RainRefraction::LayersRasterizerState");
}

void RainRefraction::LoadPresetRaindrops(const std::filesystem::path& a_presetPath)
{
	presetRaindrops = LoadRaindropTexture(a_presetPath / "enbraindrops.png", "RainRefraction::PresetRaindrops");
}

bool RainRefraction::IsManagedByENB() const
{
	const auto& effects11 = globals::features::effects11;
	return effects11.loaded && effects11.enableEffect;
}

ID3D11ShaderResourceView* RainRefraction::GetRaindropSRV() const
{
	if (IsManagedByENB() && presetRaindrops.srv)
		return presetRaindrops.srv.get();
	return defaultRaindrops.srv.get();
}

float RainRefraction::GetRainVisibility() const
{
	// The sun's direction, not its visibility: an overcast storm at noon is still day. Without a sky (interiors) it reads as day.
	float sunHeight = kDaySunHeight;
	if (const auto sky = globals::game::sky; sky && sky->sun)
		sunHeight = globals::features::skySync.GetCelestialDirection(sky, SkySync::Caster::Sun).z;
	const float t = std::clamp((sunHeight - kNightSunHeight) / (kDaySunHeight - kNightSunHeight), 0.0f, 1.0f);
	const float day = t * t * (3.0f - 2.0f * t);
	return settings.RainVisibilityNight * std::pow(settings.RainVisibilityDay / settings.RainVisibilityNight, day);
}

RainRefraction::PerFrame RainRefraction::GetCommonBufferData()
{
	// Effects 11 resolves its active state and time of day on first use each frame
	auto& effects11 = globals::features::effects11;
	if (effects11.loaded)
		effects11.CheckCommonData();

	if (!perFrameCacheChecker.IsNewFrame())
		return perFrameCache;

	// Rain rate, visibility and density have no Effects 11 counterpart, so they come from the settings in both modes
	PerFrame data{
		.Enable = settings.Enable,
		.MotionStretch = settings.MotionStretch,
		.MotionTransparency = settings.MotionTransparency,
		.RainVisibility = GetRainVisibility(),
		.ShellVisibility = settings.ShellVisibility,
		.RainRate = settings.RainRate,
		.ShellDensity = settings.ShellDensity
	};

	if (IsManagedByENB()) {
		auto& settingManager = SettingManager::GetSingleton();
		data.Enable = settingManager.GetValue<bool>(EffectManager::GetSingleton().ids.enableRain);
		data.MotionStretch = settingManager.GetInterpolatedTimeOfDayValue("MotionStretch", "RAIN");
		data.MotionTransparency = settingManager.GetInterpolatedTimeOfDayValue("MotionTransparency", "RAIN");
	}
	data.Enable = data.Enable && GetRaindropSRV() && alphaBlendState;
	const auto& footprint = IsManagedByENB() && presetRaindrops.srv ? presetRaindrops.footprint : defaultRaindrops.footprint;
	data.TextureBounds = float4{ footprint.uvBounds[0], footprint.uvBounds[1], footprint.uvBounds[2], footprint.uvBounds[3] };
	data.TextureRadiusScale = float2{ footprint.radiusScale[0], footprint.radiusScale[1] };
	data.DropVelocity = dropVelocity;
	data.FallPhase = static_cast<float>(fallPhase);

	perFrameCache = data;
	return data;
}

bool RainRefraction::IsRefractiveRainPass()
{
	auto state = globals::state;
	// Runs per draw, so reuse the last feature buffer resolve instead of re-querying settings
	return state->currentPixelDescriptor == static_cast<uint32_t>(SIE::ShaderCache::ParticleShaderTechniques::EnvCubeRain) &&
	       perFrameCache.Enable;
}

void RainRefraction::MeasureDropVelocity(RE::BSRenderPass* a_pass)
{
	if (!dropVelocityChecker.IsNewFrame())
		return;
	const auto* property = a_pass ? netimmerse_cast<RE::BSParticleShaderProperty*>(a_pass->shaderProperty) : nullptr;
	auto* emitter = property ? property->particleEmitter : nullptr;
	// Only the engine's rain emitter class, whose BSParticleShaderCubeEmitter layout the offset is read from
	static const std::uintptr_t rainVtable = RE::VTABLE_BSParticleShaderRainEmitter[0].address();
	if (!emitter || *reinterpret_cast<const std::uintptr_t*>(emitter) != rainVtable) {
		hasLastCompositeOffset = false;
		dropVelocity = {};
		return;
	}
	const auto* cube = static_cast<const RE::BSParticleShaderCubeEmitter*>(emitter);
	const RE::NiPoint3 offset = cube->compositeOffsetVector;
	const float cubeSize = std::max(cube->cubeSize, 1.0f);
	// Drops fall at their terminal velocity whatever speed the weather moves its rain at: the reference drop falls at its
	// Gunn-Kinzer speed over the game-time step, so the rain slows with Slow Time and kill cams. The wind still comes from
	// the engine, whose offset drifts the rain sideways with it. Dividing by the wall-clock step streaks the rain over a
	// real shutter.
	static const float referenceFallSpeed = (9.65f - 10.3f * std::exp(-0.6f * 0.92f)) / Util::Units::GAME_UNIT_TO_M;  // Mirrors Raindrop::TerminalVelocity(ReferenceDiameter)
	const auto* timer = RE::BSTimer::GetSingleton();
	const float seconds = timer->realTimeDelta;
	const float fall = -referenceFallSpeed * timer->delta;
	if (hasLastCompositeOffset) {
		// The offset wraps over the cube, so the step is the shortest one modulo the cube size
		const auto step = [cubeSize](float a_now, float a_last) {
			const float d = std::fmod(a_now - a_last, cubeSize);
			if (d > 0.5f * cubeSize)
				return d - cubeSize;
			if (d < -0.5f * cubeSize)
				return d + cubeSize;
			return d;
		};
		const float3 travelled{ step(offset.x, lastCompositeOffset.x), step(offset.y, lastCompositeOffset.y), fall };
		// Wrapped over kFallSpeedSteps cubes, so the extra fall of a drop at a speed step of 1 / kFallSpeedSteps is a
		// whole number of cubes when it wraps, which the shader's wrap over the cube hides
		if (std::isfinite(travelled.z))
			fallPhase = std::fmod(fallPhase + travelled.z, static_cast<double>(kFallSpeedSteps) * cubeSize);
		const float3 measured{ travelled.x / seconds, travelled.y / seconds, travelled.z / seconds };
		if (seconds > 0.0f && std::isfinite(measured.x) && std::isfinite(measured.y) && std::isfinite(measured.z)) {
			// Averaged over a few frames, so a hitch does not flash every streak to a new length
			const float blend = dropVelocity.w > 0.0f ? 0.25f : 1.0f;
			dropVelocity = float4{ std::lerp(dropVelocity.x, measured.x, blend), std::lerp(dropVelocity.y, measured.y, blend),
				std::lerp(dropVelocity.z, measured.z, blend), 1.0f };
		}
	}
	lastCompositeOffset = offset;
	hasLastCompositeOffset = true;
}

void RainRefraction::ModifyParticle(RE::BSRenderPass* a_pass)
{
	if (globals::state->currentPixelDescriptor != static_cast<uint32_t>(SIE::ShaderCache::ParticleShaderTechniques::EnvCubeRain))
		return;
	MeasureDropVelocity(a_pass);

	// The rain vertex shader reads the Enable flag whether or not refraction is active this frame
	auto context = globals::d3d::context;
	ID3D11Buffer* cbs[] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->VSSetConstantBuffers(5, 2, cbs);
	if (!perFrameCache.Enable)
		return;

	ID3D11ShaderResourceView* srv = GetRaindropSRV();
	context->PSSetShaderResources(80, 1, &srv);
}

namespace
{
	/** @brief Drops per m^3 between 0.5 and 5 mm at a rain rate in mm/h, over N0. Mirrors Raindrop::NumberDensity. */
	float VisibleDropDensity(float a_rainRate)
	{
		const float rate = 4.1f * std::pow(a_rainRate, -0.21f);
		return (std::exp(-0.5f * rate) - std::exp(-5.0f * rate)) / rate;
	}
}

void RainRefraction::DrawDropCopies()
{
	// The engine draws the rain volume once per frame; its buffers, shaders and states are still bound
	if (!dropCopyBuffer || !IsRefractiveRainPass() || !dropCopiesChecker.IsNewFrame())
		return;
	// DropDensity copies at heavy rain; lighter rain holds fewer drops, never fewer than the engine's own
	static const float referenceDensity = VisibleDropDensity(kReferenceRainRate);
	const float copies = static_cast<float>(settings.DropDensity) * VisibleDropDensity(perFrameCache.RainRate) / referenceDensity;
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
	// Each drop is a quad of four vertices and six indices; the count never reaches past the drops the vertices hold
	const UINT indexSize = indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2;
	const UINT bufferIndices = indexDesc.ByteWidth > indexOffset ? (indexDesc.ByteWidth - indexOffset) / indexSize : 0;
	const UINT drops = vertexDesc.ByteWidth > vertexOffset ? (vertexDesc.ByteWidth - vertexOffset) / vertexStride / 4 : 0;
	const UINT indexCount = std::min(bufferIndices, drops * 6);
	if (!indexCount)
		return;

	globals::profiler->BeginPass("RainRefraction::DropCopies");
	winrt::com_ptr<ID3D11Buffer> previousBuffer;
	context->VSGetConstantBuffers(kDropCopySlot, 1, previousBuffer.put());
	ID3D11Buffer* copyBuffer = dropCopyBuffer.get();
	context->VSSetConstantBuffers(kDropCopySlot, 1, &copyBuffer);
	context->DrawIndexedInstanced(indexCount, copyCount - 1, 0, 0, 0);
	ID3D11Buffer* restored = previousBuffer.get();
	context->VSSetConstantBuffers(kDropCopySlot, 1, &restored);
	globals::profiler->EndPass();
}

void RainRefraction::ParticleShaderHacks()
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
