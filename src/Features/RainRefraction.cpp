#include "RainRefraction.h"

#include <DirectXTex.h>

#include "Effects11.h"
#include "Effects11/EffectManager.h"
#include "Effects11/SettingManager.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RainRefraction::Settings,
	Enable,
	MotionStretch,
	MotionTransparency)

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
	const Util::LockedSection enbLock(IsManagedByENB(),
		T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));

	if (!defaultRaindrops.status.empty())
		Util::Text::WrappedWarning("%s", defaultRaindrops.status.c_str());

	ImGui::Checkbox(T(TKEY("enable"), "Enable"), &settings.Enable);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_tooltip"), "Renders rain as refractive drops. Requires Dynamic Cubemaps."));
	}
	ImGui::SliderFloat(T(TKEY("motion_stretch"), "Motion Stretch"), &settings.MotionStretch, kMinMotionStretch, kMaxMotionStretch, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("motion_stretch_tooltip"), "How far drops stretch along their fall velocity.\nLow values give round drops, 1 = vanilla streak length, higher values stretch further."));
	}
	ImGui::SliderFloat(T(TKEY("motion_transparency"), "Motion Transparency"), &settings.MotionTransparency, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("motion_transparency_tooltip"), "Fades the drops; higher values make rain more transparent."));
	}
}

#undef I18N_KEY_PREFIX

void RainRefraction::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.MotionStretch = std::clamp(settings.MotionStretch, kMinMotionStretch, kMaxMotionStretch);
	settings.MotionTransparency = std::clamp(settings.MotionTransparency, 0.0f, 1.0f);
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

RainRefraction::PerFrame RainRefraction::GetCommonBufferData()
{
	// Effects 11 resolves its active state and time of day on first use each frame
	auto& effects11 = globals::features::effects11;
	if (effects11.loaded)
		effects11.CheckCommonData();

	if (!perFrameCacheChecker.IsNewFrame())
		return perFrameCache;

	PerFrame data{
		.Enable = settings.Enable,
		.MotionStretch = settings.MotionStretch,
		.MotionTransparency = settings.MotionTransparency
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
	// The engine steps the offset by game time, which is this wall-clock step times the time multiplier. Dividing by
	// the wall-clock step streaks the rain over a real shutter, so it slows and shortens with Slow Time and kill cams.
	const float seconds = RE::BSTimer::GetSingleton()->realTimeDelta;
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
		const float3 travelled{ step(offset.x, lastCompositeOffset.x), step(offset.y, lastCompositeOffset.y), step(offset.z, lastCompositeOffset.z) };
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
