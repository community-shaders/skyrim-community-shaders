#include "VolumetricLighting.h"

#include "I18n/I18n.h"
#include "InteriorSun.h"
#include "PhysicalSky.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/Game.h"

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

void VolumetricLighting::DrawSettings()
{
	if (ImGui::Checkbox(T(TKEY("enable_exteriors"), "Enable Volumetric Lighting in Exteriors"), &settings.ExteriorEnabled))
		SetupVL();

	if (settings.ExteriorEnabled)
		DrawVolumetricLightingSettings(settings.ExteriorQuality, settings.ExteriorCustomSize, false, !inInterior);

	if (ImGui::Checkbox(T(TKEY("enable_interiors"), "Enable Volumetric Lighting in Interiors"), &settings.InteriorEnabled))
		SetupVL();

	if (settings.InteriorEnabled)
		DrawVolumetricLightingSettings(settings.InteriorQuality, settings.InteriorCustomSize, true, inInterior);
}

void VolumetricLighting::DrawVolumetricLightingSettings(int32_t& quality, TextureSize& customSize, const bool isInterior, const bool inLocationType)
{
	auto& [Width, Height, Depth] = FetchCurrentSizeInUnits(isInterior);
	const char* qualityNames[] = {
		T(TKEY("quality_low"), "Low"),
		T(TKEY("quality_medium"), "Medium"),
		T(TKEY("quality_high"), "High"),
		T(TKEY("quality_custom"), "Custom")
	};

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_quality"), "Interior Quality") : T(TKEY("exterior_quality"), "Exterior Quality"), &quality, 0, static_cast<uint8_t>(Quality::Count) - 1, qualityNames[std::clamp(quality, 0, static_cast<int32_t>(Quality::Count) - 1)], ImGuiSliderFlags_AlwaysClamp)) {
		if (inLocationType)
			SetupVL();
	}

	const bool isCustomQuality = static_cast<Quality>(quality) == Quality::Custom;
	if (!isCustomQuality)
		ImGui::BeginDisabled();

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_width"), "Interior Width") : T(TKEY("exterior_width"), "Exterior Width"), &Width, 1, 20, FromUnits(Width, 32), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
		customSize.Width = Width * 32;
		if (inLocationType)
			SetupVL();
	}

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_height"), "Interior Height") : T(TKEY("exterior_height"), "Exterior Height"), &Height, 1, 20, FromUnits(Height, 32), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
		customSize.Height = Height * 32;
		if (inLocationType)
			SetupVL();
	}

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_depth"), "Interior Depth") : T(TKEY("exterior_depth"), "Exterior Depth"), &Depth, 1, 64, FromUnits(Depth, 10), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
		customSize.Depth = Depth * 10;
		if (inLocationType)
			SetupVL();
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
	if (interior) {
		switch (static_cast<Quality>(settings.InteriorQuality)) {
		case Quality::Low:
			size = *gVolumetricLightingSizeLow;
			break;
		case Quality::Medium:
			size = *gVolumetricLightingSizeMedium;
			break;
		case Quality::High:
			size = defaultSizeHigh;
			break;
		case Quality::Custom:
			size = settings.InteriorCustomSize;
			break;
		default:
			break;
		}
	} else {
		switch (static_cast<Quality>(settings.ExteriorQuality)) {
		case Quality::Low:
			size = *gVolumetricLightingSizeLow;
			break;
		case Quality::Medium:
			size = *gVolumetricLightingSizeMedium;
			break;
		case Quality::High:
			size = defaultSizeHigh;
			break;
		case Quality::Custom:
			size = settings.ExteriorCustomSize;
			break;
		default:
			break;
		}
	}

	size.Height /= 32;
	size.Width /= 32;
	size.Depth /= 10;

	return size;
}

void VolumetricLighting::ApplyIfChanged(const Settings& previous)
{
	// Before the first EarlyPrepass the game addresses aren't ready; that pass applies the settings itself
	if (initialised && settings != previous)
		SetupVL();
}

void VolumetricLighting::LoadSettings(json& o_json)
{
	const Settings previous = settings;
	settings = o_json;
	settings.ExteriorQuality = std::clamp(settings.ExteriorQuality, 0, static_cast<int32_t>(Quality::Count) - 1);
	settings.InteriorQuality = std::clamp(settings.InteriorQuality, 0, static_cast<int32_t>(Quality::Count) - 1);
	// Custom sizes are stored in texels; the sliders only offer whole 32/32/10 texel steps
	for (auto* size : { &settings.ExteriorCustomSize, &settings.InteriorCustomSize }) {
		size->Width = std::clamp(size->Width, 32, 640);
		size->Height = std::clamp(size->Height, 32, 640);
		size->Depth = std::clamp(size->Depth, 10, 640);
	}
	ApplyIfChanged(previous);
}

void VolumetricLighting::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VolumetricLighting::RestoreDefaultSettings()
{
	const Settings previous = settings;
	settings = {};
	ApplyIfChanged(previous);
}

void VolumetricLighting::DataLoaded()
{
}

void VolumetricLighting::PostPostLoad()
{
	gVolumetricLightingSizeLow = reinterpret_cast<TextureSize*>(REL::RelocationID(527970, 414916).address());
	gVolumetricLightingSizeMedium = reinterpret_cast<TextureSize*>(REL::RelocationID(527973, 414919).address());
	gVolumetricLightingSizeHigh = reinterpret_cast<TextureSize*>(REL::RelocationID(527976, 414922).address());
	defaultSizeHigh = *gVolumetricLightingSizeHigh;

	// Ensure the VL raymarch compute shader is only dispatched once, rather than once for every level of depth
	// The updated raymarch shader iterates through the depth now instead
	// Skip the first call, the second call has read/write texture setup in the correct order
	REL::safe_fill(REL::RelocationID(100309, 107023).address() + REL::Relocate(0xA4, 0x406), REL::NOP, 3);
	// Exit the loop after the first iteration
	REL::safe_fill(REL::RelocationID(100309, 107023).address() + REL::Relocate(0x147, 0x4A9), REL::NOP, 6);
}

void VolumetricLighting::SetupResources()
{
	delete vlDataCB;
	vlDataCB = new ConstantBuffer(ConstantBufferDesc<VLData>(), "VolumetricLighting::VLDataCB");
}

void VolumetricLighting::EarlyPrepass()
{
	int32_t width = static_cast<int32_t>(globals::game::graphicsState->screenWidth);
	int32_t height = static_cast<int32_t>(globals::game::graphicsState->screenHeight);

	if (width != fullScreenX || height != fullScreenY) {
		blurHCS = nullptr;
		blurVCS = nullptr;
	}

	fullScreenX = width;
	fullScreenY = height;

	// The blur targets are allocated at the full screen size, but under dynamic resolution only
	// the top-left render area holds valid data. Clamping and dispatching against the full size
	// makes the blur taps read stale pixels from outside that area along the right/bottom edges.
	const float2 renderSize = Util::ConvertToDynamic(float2{ (float)width, (float)height });

	vlData.screenX = std::max(1, static_cast<int32_t>(renderSize.x));
	vlData.screenY = std::max(1, static_cast<int32_t>(renderSize.y));
	vlData.screenXMin1 = vlData.screenX - 1;
	vlData.screenYMin1 = vlData.screenY - 1;
	vlDataCB->Update(vlData);

	const auto interiorCell = RE::TES::GetSingleton()->interiorCell;
	const bool currentlyInInterior = interiorCell != nullptr;

	const bool currentlyInInteriorWithSun = InteriorSun::IsInteriorWithSun(interiorCell);

	if (initialised && currentlyInInterior == inInterior && currentlyInInteriorWithSun == inInteriorWithSun)
		return;

	initialised = true;
	inInterior = currentlyInInterior;
	inInteriorWithSun = currentlyInInteriorWithSun;
	SetupVL();
}

void VolumetricLighting::SetupVL()
{
	if (inInterior) {
		*globals::game::bEnableVolumetricLighting = settings.InteriorEnabled && inInteriorWithSun;
		*gVolumetricLightingSizeHigh = static_cast<Quality>(settings.InteriorQuality) == Quality::Custom ? settings.InteriorCustomSize : defaultSizeHigh;
		SetVLQuality(GetVLDescriptor(), settings.InteriorQuality);
	} else {
		*globals::game::bEnableVolumetricLighting = settings.ExteriorEnabled;
		*gVolumetricLightingSizeHigh = static_cast<Quality>(settings.ExteriorQuality) == Quality::Custom ? settings.ExteriorCustomSize : defaultSizeHigh;
		SetVLQuality(GetVLDescriptor(), settings.ExteriorQuality);
	}
}

VolumetricLighting::VolumetricLightingDescriptor& VolumetricLighting::GetVLDescriptor()
{
	using func_t = decltype(&VolumetricLighting::GetVLDescriptor);
	static REL::Relocation<func_t> func{ REL::RelocationID(100297, 107014) };
	return func();
}

void VolumetricLighting::SetVLQuality(VolumetricLightingDescriptor& descriptor, const uint32_t quality)
{
	using func_t = void (*)(VolumetricLightingDescriptor&, uint32_t);
	static REL::Relocation<func_t> func{ REL::RelocationID(100299, 107016).address() };

	const uint32_t level = std::min(quality, 2u);
	const TextureSize& size = *std::array{ gVolumetricLightingSizeLow, gVolumetricLightingSizeMedium, gVolumetricLightingSizeHigh }[level];

	// The game creates both volumes anew on every call. It only releases the old ones if light shafts were drawn since
	// the last call, so an interior without sun would leave its volumes behind.
	using Volume = RE::RENDER_TARGETS_3D;
	auto& volumes = globals::game::renderer->GetRendererData().texture3DRenderTargets;
	if (auto* texture = reinterpret_cast<ID3D11Texture3D*>(volumes[Volume::kVOLUMETRIC_LIGHTING_ACCUMULATION].unk00)) {
		D3D11_TEXTURE3D_DESC desc;
		texture->GetDesc(&desc);
		if (size == TextureSize{ static_cast<int32_t>(desc.Width), static_cast<int32_t>(desc.Height), static_cast<int32_t>(desc.Depth) })
			return;
	}
	for (auto index : { Volume::kVOLUMETRIC_LIGHTING_ACCUMULATION, Volume::kVOLUMETRIC_LIGHTING_ACCUMULATION_COPY }) {
		auto& volume = volumes[index];
		// Texture, unordered access view and shader resource view
		for (auto* pointer : { &volume.unk00, &volume.unk08, &volume.unk10 })
			if (auto* object = reinterpret_cast<IUnknown*>(std::exchange(*pointer, 0)))
				object->Release();
	}
	func(descriptor, level);
}

RE::BSImagespaceShader* VolumetricLighting::CreateShader(const std::string_view& name, const std::string_view& fileName, RE::BSComputeShader* computeShader)
{
	auto shader = RE::BSImagespaceShader::Create();
	shader->shaderType = RE::BSShader::Type::ImageSpace;
	shader->fxpFilename = fileName.data();
	shader->name = name.data();
	shader->originalShaderName = fileName.data();
	shader->computeShader = computeShader;
	shader->isComputeShader = true;
	return shader;
}

RE::BSImagespaceShader* VolumetricLighting::GetOrCreateGenerateCS(RE::BSComputeShader* computeShader)
{
	// Not named after the game's shader: files or cached bytecode of a per-slice version must never run as a one-pass dispatch
	if (generateCS == nullptr)
		generateCS = CreateShader("BSImagespaceShaderVolumetricLightingGenerateCS", "ISVolumetricLightingAccumulateCS", computeShader);
	return generateCS;
}

RE::BSImagespaceShader* VolumetricLighting::GetOrCreateRaymarchCS(RE::BSComputeShader* computeShader)
{
	if (raymarchCS == nullptr)
		raymarchCS = CreateShader("BSImagespaceShaderVolumetricLightingRaymarchCS", "ISVolumetricLightingRaymarchCS", computeShader);
	return raymarchCS;
}

RE::BSImagespaceShader* VolumetricLighting::GetOrCreateBlurHCS(RE::BSComputeShader* computeShader)
{
	if (blurHCS == nullptr)
		blurHCS = CreateShader("BSImagespaceShaderVolumetricLightingBlurHCS", BlurHCSFileName, computeShader);
	return blurHCS;
}

RE::BSImagespaceShader* VolumetricLighting::GetOrCreateBlurVCS(RE::BSComputeShader* computeShader)
{
	if (blurVCS == nullptr)
		blurVCS = CreateShader("BSImagespaceShaderVolumetricLightingBlurVCS", BlurVCSFileName, computeShader);
	return blurVCS;
}

void VolumetricLighting::SetDimensionsCB() const
{
	auto cb = vlDataCB->CB();
	globals::d3d::context->CSSetConstantBuffers(1, 1, &cb);
}

void VolumetricLighting::SetGenerateResources(const bool bind) const
{
	const auto& physicalSky = globals::features::physicalSky;
	if (!physicalSky.loaded)
		return;

	auto* context = globals::d3d::context;
	// The game binds no per-frame buffer for this dispatch, but the shadow volume lookup reads the camera position from it
	if (bind) {
		ID3D11Buffer* perFrame = *globals::game::perFrame.get();
		context->CSSetConstantBuffers(PerFrameSlot, 1, &perFrame);
	}
	// Last frame's volume, since Physical Sky renders it after this pass; cleared after so its UAV bind doesn't conflict
	ID3D11ShaderResourceView* shadowVolume = bind && physicalSky.texShadowVolume ? physicalSky.texShadowVolume->srv.get() : nullptr;
	ID3D11ShaderResourceView* shadowMean = bind && physicalSky.texCloudShadowMean ? physicalSky.texCloudShadowMean->srv.get() : nullptr;
	context->CSSetShaderResources(CloudShadowVolumeSlot, 1, &shadowVolume);
	context->CSSetShaderResources(CloudShadowMeanSlot, 1, &shadowMean);
}

void VolumetricLighting::OnGenerateDispatch(const bool isReplaced, uint32_t& threadGroupCountZ)
{
	volumeAccumulated = isReplaced;
	if (isReplaced)
		threadGroupCountZ = 1;
}

void VolumetricLighting::SetGroupCountsHCS(uint32_t& threadGroupCountX, uint32_t& threadGroupCountY) const
{
	threadGroupCountX = (vlData.screenX + BlurThreadGroupSizeX - BlurWindow * 2u - 1u) / (BlurThreadGroupSizeX - BlurWindow * 2u);
	// One group per row, so the game's full-height count would blur rows outside the dynamic resolution area.
	threadGroupCountY = static_cast<uint32_t>(vlData.screenY);
}

void VolumetricLighting::SetGroupCountsVCS(uint32_t& threadGroupCountX, uint32_t& threadGroupCountY) const
{
	// One group per column, so the game's full-width count would blur columns outside the dynamic resolution area.
	threadGroupCountX = static_cast<uint32_t>(vlData.screenX);
	threadGroupCountY = (vlData.screenY + BlurThreadGroupSizeY - BlurWindow * 2u - 1u) / (BlurThreadGroupSizeY - BlurWindow * 2u);
}

#undef I18N_KEY_PREFIX
