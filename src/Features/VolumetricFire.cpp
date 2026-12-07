#include "VolumetricFire.h"

#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <imgui.h>
#include <numeric>

#include "Deferred.h"
#include "Features/Effects11/D3D11StateBackup.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"

#define I18N_KEY_PREFIX "feature.volumetric_fire."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VolumetricFire::Settings,
	Enabled,
	MaxDistance,
	Quality,
	MaxFires,
	Intensity,
	CoreBoost,
	Highlight,
	SizeScale,
	IndoorSmoke,
	TopFade,
	MaxSmallFires,
	SmallDistance,
	HideFlameCards,
	FlameOpacity,
	DarkShading,
	MaxVolumes,
	HalfResolution,
	Translated,
	SpikeBisect)

namespace
{
	constexpr int kMaxFiresLimit = 32;
	constexpr int kMaxVolumesLimit = 128;
	constexpr uint32_t kScanInterval = 15;                              // frames between checks of the tracked fires
	constexpr uint32_t kNoRootInterval = 3;                             // frames between looks at a reference loaded without its 3D ...
	constexpr uint8_t kNoRootTries = 120;                               // ... this many times (about 6 s at 60 fps)
	constexpr std::chrono::microseconds kScanBudget{ 30 };              // the reference queue's time per frame
	constexpr float kStepVox[4] = { 2.0f, 1.25f, 0.9f, 0.6f };          // march step (voxels) per quality
	constexpr float kMaxSteps[4] = { 128.0f, 256.0f, 320.0f, 512.0f };  // enough for the box's diagonal at that step: the flame tops are never cut off
	constexpr float kMaxLod = 2.0f;                                     // the coarsest mip a far fire samples
	constexpr float kFlameShare = 0.45f;                                // the visible flames' share of the box height
	constexpr float kDefaultSize = 0.8f;                                // Size's default: volumes are placed at it, the slider scales them
	constexpr float kKeepBand = 0.25f;                                  // a drawn fire counts as this much nearer when the nearest are chosen
	constexpr uint16_t kSwitchFrames = 45;                              // frames wanting the other side before a fire changes over
	constexpr float kCloseShare = 0.25f;                                // a box covering more of the screen is marched at a longer step ...
	constexpr float kCloseStepMax = 2.5f;                               // ... up to this many times the step
	constexpr uint32_t kReleaseFrames = 600;                            // a kind no fire has wanted for this many frames ...
	constexpr std::chrono::seconds kReleaseSeconds{ 30 };               // ... and this long is released (a fire disabled for a while and enabled again finds it resident)
	constexpr int kTableFormat = 1;                                     // the FireMeshes.json format this build reads

	std::string Lower(std::string a_s)
	{
		std::transform(a_s.begin(), a_s.end(), a_s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		std::replace(a_s.begin(), a_s.end(), '/', '\\');
		return a_s;
	}

	float SrgbToLinear(float c)
	{
		c /= 255.0f;
		return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
	}

	// a finite value in [a_min, a_max]; anything else (NaN, inf) the default
	float Clamped(float a_value, float a_min, float a_max, float a_default)
	{
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}

	// a pack's numbers: a wrong type, a non-finite value or a missing key gives the default (a pack never throws)
	float Get(const json& a_j, const char* a_key, float a_default)
	{
		if (!a_j.is_object())
			return a_default;
		auto it = a_j.find(a_key);
		if (it == a_j.end() || !it->is_number())
			return a_default;
		const float v = it->get<float>();
		return std::isfinite(v) ? v : a_default;
	}

	// n numbers from an array (at least n long, every one finite), else false and a_out untouched
	bool GetN(const json& a_j, const char* a_key, float* a_out, size_t a_n)
	{
		if (!a_j.is_object())
			return false;
		auto it = a_j.find(a_key);
		if (it == a_j.end() || !it->is_array() || it->size() < a_n)
			return false;
		float v[4]{};
		for (size_t i = 0; i < a_n; i++) {
			if (!(*it)[i].is_number() || !std::isfinite(v[i] = (*it)[i].get<float>()))
				return false;
		}
		std::copy_n(v, a_n, a_out);
		return true;
	}

	float3 Get3(const json& a_j, const char* a_key, float3 a_default)
	{
		float v[3];
		return GetN(a_j, a_key, v, 3) ? float3{ v[0], v[1], v[2] } : a_default;
	}

	bool GetBool(const json& a_j, const char* a_key, bool a_default)
	{
		if (!a_j.is_object())
			return a_default;
		auto it = a_j.find(a_key);
		return it != a_j.end() && it->is_boolean() ? it->get<bool>() : a_default;
	}

	std::string GetString(const json& a_j, const char* a_key, const std::string& a_default = {})
	{
		if (!a_j.is_object())
			return a_default;
		auto it = a_j.find(a_key);
		return it != a_j.end() && it->is_string() ? it->get<std::string>() : a_default;
	}

	int GetInt(const json& a_j, const char* a_key, int a_default)
	{
		if (!a_j.is_object())
			return a_default;
		auto it = a_j.find(a_key);
		return it != a_j.end() && it->is_number_integer() ? it->get<int>() : a_default;
	}

	// set at process exit: a kind's loader stops between frames (the device may already be going away)
	std::atomic<bool> stopping = false;

	// one frame: a BC1 3D texture with its mips
	winrt::com_ptr<ID3D11ShaderResourceView> LoadVolume(const std::filesystem::path& a_path)
	{
		DirectX::ScratchImage image;
		if (FAILED(DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image)))
			return nullptr;
		if (image.GetMetadata().dimension != DirectX::TEX_DIMENSION_TEXTURE3D)
			return nullptr;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		if (FAILED(DirectX::CreateShaderResourceView(globals::d3d::device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), srv.put())))
			return nullptr;
		return srv;
	}
}

////////////////////////////////////////////////////////////////////////////////////

void VolumetricFire::RestoreDefaultSettings()
{
	settings = {};
}

void VolumetricFire::LoadSettings(json& o_json)
{
	try {
		settings = o_json;
	} catch (const std::exception& e) {
		logger::warn("[VolumetricFire] settings unreadable ({}): defaults", e.what());
		settings = {};
	}
	Sanitize();
}

// every setting inside its slider's range (a hand-edited settings file or a typed-in value never reaches the draw out of range)
void VolumetricFire::Sanitize()
{
	auto& s = settings;
	const Settings d{};
	s.MaxDistance = Clamped(s.MaxDistance, 500.0f, 8000.0f, d.MaxDistance);
	s.Quality = std::clamp(s.Quality, 0, 3);
	s.MaxFires = std::clamp(s.MaxFires, 1, kMaxFiresLimit);
	s.Intensity = Clamped(s.Intensity, 0.0f, 2.0f, d.Intensity);
	s.CoreBoost = Clamped(s.CoreBoost, 0.0f, 3.0f, d.CoreBoost);
	s.Highlight = Clamped(s.Highlight, 0.0f, 8.0f, d.Highlight);
	s.SizeScale = Clamped(s.SizeScale, 0.25f, 3.0f, d.SizeScale);
	s.MaxSmallFires = std::clamp(s.MaxSmallFires, 0, 64);
	s.SmallDistance = Clamped(s.SmallDistance, 200.0f, 4000.0f, d.SmallDistance);
	s.IndoorSmoke = Clamped(s.IndoorSmoke, 0.0f, 1.0f, d.IndoorSmoke);
	s.TopFade = Clamped(s.TopFade, 0.2f, 1.0f, d.TopFade);
	s.FlameOpacity = Clamped(s.FlameOpacity, 0.0f, 3.0f, d.FlameOpacity);
	s.DarkShading = Clamped(s.DarkShading, 0.0f, 3.0f, d.DarkShading);
	s.MaxVolumes = std::clamp(s.MaxVolumes, 1, kMaxVolumesLimit);
	s.SpikeBisect = std::clamp(s.SpikeBisect, 0, 2);
}

void VolumetricFire::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VolumetricFire::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable"), "Enable"), &settings.Enabled);
	// switched at once: DrawFires sees the change and places every fire again for the other look
	ImGui::Checkbox(T(TKEY("translated"), "Each Fire's Own Flame"), &settings.Translated);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("translated_tip"), "Draw each fire's own flame (its mesh's flame texture, colours and motion) as the volume. Off: a baked fire from the fire data is drawn for every fire."));
	ImGui::SliderFloat(T(TKEY("max_distance"), "Max Distance"), &settings.MaxDistance, 500.0f, 8000.0f, "%.0f units");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("max_distance_tip"), "Fires farther than this keep their mesh flames."));
	const char* qualities[] = { T(TKEY("quality_low"), "Low"), T(TKEY("quality_medium"), "Medium"), T(TKEY("quality_high"), "High"), T(TKEY("quality_ultra"), "Ultra") };
	ImGui::SliderInt(T(TKEY("quality"), "Quality"), &settings.Quality, 0, 3, qualities[std::clamp(settings.Quality, 0, 3)]);
	ImGui::SliderInt(T(TKEY("max_fires"), "Max Fires"), &settings.MaxFires, 1, kMaxFiresLimit);
	ImGui::SliderInt(T(TKEY("max_volumes"), "Max Volumes"), &settings.MaxVolumes, 1, kMaxVolumesLimit);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("max_volumes_tip"), "The flame volumes drawn at most (a fire has one to eight): the nearest fires that fit. A drawn fire keeps its place until another is clearly nearer; the rest keep their mesh flames."));
	ImGui::Checkbox(T(TKEY("half_resolution"), "Half Resolution"), &settings.HalfResolution);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("half_resolution_tip"), "March the fires at half resolution and upsample them along the scene's depth: about a quarter of the cost."));
	ImGui::SliderInt(T(TKEY("max_small_fires"), "Max Torches"), &settings.MaxSmallFires, 0, 64);
	ImGui::SliderFloat(T(TKEY("small_distance"), "Torch Distance"), &settings.SmallDistance, 200.0f, 4000.0f, "%.0f units");
	ImGui::SliderFloat(T(TKEY("intensity"), "Intensity"), &settings.Intensity, 0.0f, 2.0f, "%.3f");
	ImGui::SliderFloat(T(TKEY("core_boost"), "Hot Core"), &settings.CoreBoost, 0.0f, 3.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("core_boost_tip"), "Extra brightness in the hottest, lowest part of the flames. 0 = none."));
	ImGui::SliderFloat(T(TKEY("highlight"), "Highlight Limit"), &settings.Highlight, 0.0f, 8.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("highlight_tip"), "The brightest the fire gets; lower keeps the flame cores yellow instead of white. 0 = no limit."));
	ImGui::SliderFloat(T(TKEY("size"), "Size"), &settings.SizeScale, 0.25f, 3.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("indoor_smoke"), "Indoor Smoke"), &settings.IndoorSmoke, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("top_fade"), "Top Fade"), &settings.TopFade, 0.2f, 1.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("flame_opacity"), "Flame Opacity"), &settings.FlameOpacity, 0.0f, 3.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("flame_opacity_tip"), "How much the flames hide what is behind them. 0 = see-through, as additive flames."));
	ImGui::SliderFloat(T(TKEY("dark_shading"), "Dark Shading"), &settings.DarkShading, 0.0f, 3.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("dark_shading_tip"), "The cooler flame tongues darken what is behind them, so the hot core stands out in daylight. 0 = off."));
	ImGui::Checkbox(T(TKEY("hide_cards"), "Hide Mesh Flames Where Drawn"), &settings.HideFlameCards);
	if (!settings.Enabled || !settings.HideFlameCards)
		UnhideAll();
}

void VolumetricFire::DrawDebugSection()
{
	ImGui::Text(T(TKEY("kinds_installed"), "Kinds installed: %d"), static_cast<int>(kinds.size()));
	for (auto& k : kinds)
		ImGui::BulletText(T(TKEY("kind_status"), "%s: %d frames at %.0f fps, %.1f MB resident"), k.name.c_str(), k.frameCount, k.fps, k.frames.empty() ? 0.0 : k.bytes / 1048576.0);
	ImGui::Text(T(TKEY("fires_tracked"), "Fires tracked: %d, drawn last frame: %d"), static_cast<int>(tracked.size()), drawnLastFrame);
}

void VolumetricFire::SetupResources()
{
	if (REL::Module::IsVR()) {
		logger::info("[VolumetricFire] not available in VR yet (single-view pass): fires keep their mesh flames");
		return;
	}
	// the kinds first: with no fire data installed nothing is created on the GPU
	LoadKinds();
	if (kinds.empty())
		return;
	auto device = globals::d3d::device;

	fireCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<FireCB>(), "VolumetricFire::FireCB");

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxAnisotropy = 1;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, volumeSampler.put()));
	Util::SetResourceName(volumeSampler.get(), "VolumetricFire::VolumeSampler");
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, cardSampler.put()));
	Util::SetResourceName(cardSampler.get(), "VolumetricFire::CardSampler");

	// rgb added, the scene behind multiplied by the smoke's transmittance (alpha); alpha left as it was
	D3D11_BLEND_DESC blendDesc{};
	blendDesc.RenderTarget[0].BlendEnable = TRUE;
	blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, blendState.put()));
	Util::SetResourceName(blendState.get(), "VolumetricFire::Blend");
	// the half-resolution fire target (cleared to no light, transmittance 1): the transmittance multiplies too
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_SRC_ALPHA;
	DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, accumulateState.put()));
	Util::SetResourceName(accumulateState.get(), "VolumetricFire::Accumulate");

	D3D11_RASTERIZER_DESC rasterDesc{};
	rasterDesc.FillMode = D3D11_FILL_SOLID;
	rasterDesc.CullMode = D3D11_CULL_NONE;
	rasterDesc.DepthClipEnable = FALSE;
	rasterDesc.ScissorEnable = TRUE;
	DX::ThrowIfFailed(device->CreateRasterizerState(&rasterDesc, rasterState.put()));
	Util::SetResourceName(rasterState.get(), "VolumetricFire::Raster");

	D3D11_DEPTH_STENCIL_DESC depthDesc{};
	depthDesc.DepthEnable = FALSE;
	depthDesc.StencilEnable = FALSE;
	DX::ThrowIfFailed(device->CreateDepthStencilState(&depthDesc, depthState.put()));
	Util::SetResourceName(depthState.get(), "VolumetricFire::DepthOff");

	CompileShaders();
}

void VolumetricFire::ClearShaderCache()
{
	fireVS = nullptr;
	firePS = nullptr;
	compositePS = nullptr;
	translatedPS = nullptr;
	if (fireCB)  // the resources exist (fire data installed, not VR)
		CompileShaders();
}

void VolumetricFire::CompileShaders()
{
	if (auto vs = reinterpret_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricFire\\VolumetricFire.hlsl", {}, "vs_5_0", "MainVS")))
		fireVS.attach(vs), Util::SetResourceName(vs, "VolumetricFire::VS");
	if (auto ps = reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricFire\\VolumetricFire.hlsl", {}, "ps_5_0", "MainPS")))
		firePS.attach(ps), Util::SetResourceName(ps, "VolumetricFire::PS");
	if (auto ps = reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricFire\\VolumetricFire.hlsl", {}, "ps_5_0", "CompositePS")))
		compositePS.attach(ps), Util::SetResourceName(ps, "VolumetricFire::CompositePS");
	if (auto ps = reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricFire\\VolumetricFire.hlsl", {}, "ps_5_0", "TranslatedPS")))
		translatedPS.attach(ps), Util::SetResourceName(ps, "VolumetricFire::TranslatedPS");
}

void VolumetricFire::LoadKinds()
{
	kinds.clear();
	baseHasFlames.clear();
	LoadDetection();
	ScanPacks();
	LoadTable();
	kindsLoaded = true;
	const std::filesystem::path root = "Data\\Shaders\\VolumetricFire";
	std::error_code ec;
	if (!std::filesystem::is_directory(root, ec)) {
		logger::info("[VolumetricFire] {} not found: no fire data installed, the feature does nothing", root.string());
		return;
	}
	// the kind folders: the default pack's (Data\Shaders\VolumetricFire\<Kind>), then each pack's (Packs\<Pack>\<Kind>); a kind
	// name in several packs: the highest priority wins (then the pack name sorting last)
	struct KindDir
	{
		std::filesystem::path path;
		const Pack* pack;
	};
	std::vector<KindDir> dirs;
	auto listDirs = [&](const std::filesystem::path& a_root, const Pack* a_pack) {
		std::vector<std::filesystem::path> found;
		for (std::filesystem::directory_iterator it(a_root, ec), end; !ec && it != end; it.increment(ec)) {
			if (it->is_directory(ec) && (a_pack || Lower(it->path().filename().string()) != "packs"))
				found.push_back(it->path());
		}
		ec.clear();
		std::sort(found.begin(), found.end());  // the same kind order (and the same default kinds) whatever the file system lists first
		for (auto& f : found)
			dirs.push_back({ f, a_pack });
	};
	listDirs(root, nullptr);
	for (auto& pack : packs)
		listDirs(pack.dir, &pack);
	auto addKind = [&](Kind&& k, const Pack* a_pack) {
		k.priority = a_pack ? a_pack->priority : 0;
		k.pack = a_pack ? a_pack->name : "(default)";
		for (auto& other : kinds) {
			if (Lower(other.name) != Lower(k.name))
				continue;
			const bool wins = k.priority != other.priority ? k.priority > other.priority : k.pack > other.pack;
			logger::info("[VolumetricFire] kind {}: pack '{}' ({}) {} pack '{}' ({})", k.name, k.pack, k.priority, wins ? "replaces" : "loses to", other.pack, other.priority);
			if (wins)
				other = std::move(k);
			return;
		}
		kinds.push_back(std::move(k));
	};
	for (auto& [dirPath, dirPack] : dirs) {
		const auto name = dirPath.filename().string();
		const auto jsonPath = dirPath / (name + ".json");
		if (!std::filesystem::exists(jsonPath, ec))
			continue;
		try {
			std::ifstream f(jsonPath);
			json j = json::parse(f, nullptr, false, true);
			if (j.is_discarded() || !j.is_object()) {
				logger::warn("[VolumetricFire] kind {}: {} is not a JSON object, skipped", name, jsonPath.string());
				continue;
			}
			Kind k;
			k.name = name;
			k.fps = Clamped(Get(j, "fps", 60.0f), 1.0f, 240.0f, 60.0f);
			k.sizeUnits = Get3(j, "sizeUnits", k.sizeUnits);
			k.sizeUnits = { std::clamp(k.sizeUnits.x, 1.0f, 4096.0f), std::clamp(k.sizeUnits.y, 1.0f, 4096.0f), std::clamp(k.sizeUnits.z, 1.0f, 4096.0f) };
			k.originUnits = Get3(j, "originUnits", k.originUnits);
			k.refFlameRadius = std::max(Get(j, "refFlameRadius", k.refFlameRadius), 1.0f);
			k.anchorDrop = Get(j, "anchorDrop", k.anchorDrop);
			k.line = GetBool(j, "line", false);
			k.isSmall = GetBool(j, "small", false);
			k.refFlameHeight = std::max(Get(j, "refFlameHeight", k.refFlameHeight), 1.0f);
			k.refWidth = std::max(Get(j, "refWidth", k.refWidth), 1.0f);
			k.flameBase = std::clamp(Get(j, "flameBase", k.flameBase), 0.0f, 0.9f);
			k.flameTop = Get(j, "flameTop", k.flameTop);
			if (k.flameTop <= k.flameBase + 0.05f) {
				// the old share, taken of the box above the flame base so the top stays above it (the old value at base 0)
				const float share = k.line ? 0.5f : kFlameShare;
				k.flameTop = k.flameBase + (1.0f - k.flameBase) * share;
			}
			k.flameTop = std::min(k.flameTop, 1.0f);
			k.resolution = Get3(j, "resolution", k.resolution);
			k.resolution = { std::clamp(k.resolution.x, 1.0f, 1024.0f), std::clamp(k.resolution.y, 1.0f, 1024.0f), std::clamp(k.resolution.z, 1.0f, 1024.0f) };
			k.flamePeak = std::max(Get(j, "flamePeak", 1.0f), 1e-3f);
			k.densityPeak = std::max(Get(j, "densityPeak", 1.0f), 1e-3f);
			k.voxelCm = std::max(Get(j, "voxelCm", 1.0f), 1e-3f);
			const json look = j.contains("look") && j["look"].is_object() ? j["look"] : json::object();
			if (GetBool(j, "translated", false)) {
				// no frames: each fire's own flame cards are the volume
				k.translated = true;
				k.translatedLook = { Get(look, "Emission", k.translatedLook.x), Get(look, "Absorb", k.translatedLook.y), Get(look, "CoolAbsorb", k.translatedLook.z),
					std::clamp(Get(look, "Taper", k.translatedLook.w), 0.0f, 0.9f) };
				k.secondWeight = Get(look, "SecondLayer", k.secondWeight);
				logger::info("[VolumetricFire] kind {}: translated (each fire's own flame cards as the volume): emission {:.2f}, absorb {:.2f}, cool absorb {:.2f}, taper {:.2f}, second layer {:.2f}",
					name, k.translatedLook.x, k.translatedLook.y, k.translatedLook.z, k.translatedLook.w, k.secondWeight);
				addKind(std::move(k), dirPack);
				continue;
			}
			if (auto grad = look.find("Gradient"); grad != look.end() && grad->is_array()) {
				for (auto& g : *grad) {
					const bool numbers = g.is_array() && g.size() == 4 && std::all_of(g.begin(), g.end(), [](const json& x) { return x.is_number(); });
					if (numbers && k.gradient.size() < 16)
						k.gradient.push_back({ std::clamp(g[0].get<float>(), 0.0f, 1.0f), SrgbToLinear(Clamped(g[1].get<float>(), 0.0f, 255.0f, 0.0f)), SrgbToLinear(Clamped(g[2].get<float>(), 0.0f, 255.0f, 0.0f)), SrgbToLinear(Clamped(g[3].get<float>(), 0.0f, 255.0f, 0.0f)) });
				}
				std::sort(k.gradient.begin(), k.gradient.end(), [](const float4& a, const float4& b) { return a.x < b.x; });
			}
			const float3 scatter = Get3(look, "ScatterColour", { 1.0f, 0.42f, 0.12f });
			k.p[0] = { Get(look, "FlameGain", 1.1f), Get(look, "Emission", 1.5f), Get(look, "ShapePow", 2.2f), Get(look, "Intensity", 1.0f) };
			k.p[1] = { 0.0f, 1.0f, Get(look, "RemapRamp", 1.0f), Get(look, "GradEnd", 1.0f) };
			k.p[2] = { Get(look, "SharpFlames", 2.0f), Get(look, "SharpTemp", 0.0f), Get(look, "SharpSmoke", 1.5f), Get(look, "SharpMip", 2.0f) };
			k.p[3] = { Get(look, "SmokeAbsorb", 0.35f), Get(look, "SmokeAlbedo", 0.25f), Get(look, "SmokeAmbient", 0.3f), Get(look, "FlameAbsorb", 0.0f) };
			k.p[4] = { Get(look, "ScatterGain", 6.0f), Get(look, "ScatterMip", 4.0f), Get(look, "ShadowDensity", 1.0f), Get(look, "ShadowSteps", 3.0f) };
			k.p[5] = { scatter.x, scatter.y, scatter.z, Get(look, "ShadowVox", 12.0f) };
			k.p[6] = { Get(look, "StepVox", 1.25f), Get(look, "MaxSteps", 256.0f), k.flamePeak, Get(look, "SmokeClear", 2.0f) };
			k.p[7] = { Get(look, "Yellow", 0.6f), Get(look, "CoreKnee", 3.0f), Get(look, "YellowLo", 0.2f), Get(look, "YellowHi", 0.45f) };
			k.cool = { Get(look, "CoolAbsorb", 0.0f), Get(look, "CoolLo", 0.05f), Get(look, "CoolHi", 0.35f) };
			// the values that set a loop's length or a mip inside what the shader can afford (a pack's ShadowSteps of 1e6 would
			// hang the GPU), the rest never negative
			k.p[4].w = std::clamp(k.p[4].w, 0.0f, 8.0f);  // ShadowSteps
			k.p[4].y = std::clamp(k.p[4].y, 0.0f, 8.0f);  // ScatterMip
			k.p[2].w = std::clamp(k.p[2].w, 0.0f, 8.0f);  // SharpMip
			for (auto* v : { &k.p[0].x, &k.p[0].y, &k.p[0].z, &k.p[0].w, &k.p[1].z, &k.p[1].w, &k.p[3].x, &k.p[3].y, &k.p[3].z, &k.p[3].w, &k.p[4].x, &k.p[4].z,
					 &k.p[5].w, &k.p[6].w, &k.p[7].y, &k.cool.x })
				*v = std::clamp(*v, 0.0f, 1e4f);
			k.plain = GetBool(j, "plainLook", false);
			// colour by temperature: "gradient" (the Gradient above) or "blackbody" (Planck's hue at BlackbodyKelvin)
			const std::string colour = Lower(GetString(look, "Colour", GetString(look, "Color", "gradient")));
			k.blackbody = colour == "blackbody";
			if (colour != "gradient" && colour != "blackbody")
				logger::warn("[VolumetricFire] kind {}: look Colour '{}' unknown (gradient or blackbody): gradient", name, colour);
			if (float v[2]; GetN(look, "BlackbodyKelvin", v, 2))
				k.kelvin = { std::clamp(v[0], 300.0f, 40000.0f), std::clamp(v[1], 300.0f, 40000.0f) };
			k.gradientShare = Clamped(Get(look, "GradientShare", k.gradientShare), 0.0f, 1.0f, 0.0f);
			// the detail motion on the flame tips (0 = none, the default: a kind looks as it was baked)
			k.turbulence = Clamped(Get(look, "Turbulence", k.turbulence), 0.0f, 16.0f, 0.0f);
			k.turbulenceScale = Clamped(Get(look, "TurbulenceScale", k.turbulenceScale), 1.0f, 128.0f, 8.0f);
			k.turbulenceSpeed = Clamped(Get(look, "TurbulenceSpeed", k.turbulenceSpeed), -16.0f, 16.0f, 0.6f);
			k.turbulenceStart = Clamped(Get(look, "TurbulenceStart", k.turbulenceStart), 0.0f, 1.0f, 0.25f);
			k.turbulenceFull = Clamped(Get(look, "TurbulenceFull", k.turbulenceFull), 0.0f, 1.0f, 0.7f);
			k.turbulenceOctave = GetBool(look, "TurbulenceOctave", false);
			k.softness = Clamped(Get(look, "Softness", k.softness), 0.0f, 1.0f, 0.0f);
			k.highlight = Get(look, "Highlight", -1.0f);
			k.flowPeriod = Clamped(Get(look, "FlowPeriod", k.flowPeriod), 0.1f, 20.0f, 1.5f);
			k.fuelGlow = Clamped(Get(look, "FuelGlow", k.fuelGlow), 0.0f, 16.0f, 0.0f);
			k.colourMix = Clamped(Get(look, "ColourMix", k.colourMix), 0.0f, 1.0f, 1.0f);
			// the optional channels: declared in the json, their files checked here (a declared channel with no files is
			// dropped with a warning; the fire still draws from its frames)
			k.velocityMax = Clamped(Get(j, "velocityMax", 0.0f), 0.0f, 1e4f, 0.0f);
			k.hasAux = GetBool(j, "aux", false);
			k.hasColour = GetBool(j, "colour", GetBool(j, "color", false));
			if (k.gradient.size() < 2)
				k.gradient = { { 0.0f, 0.06f, 0.01f, 0.0f }, { 1.0f, 1.0f, 0.45f, 0.1f } };

			if (const int format = GetInt(j, "format", 1); format != 2) {
				logger::warn("[VolumetricFire] {}: data format {} is not supported (2 = BC1 frames, blended): update the fire data", name, format);
				continue;
			}
			k.dir = dirPath;
			k.frameCount = std::clamp(GetInt(j, "frames", 0), 0, 4096);
			if (k.frameCount <= 0 || !std::filesystem::exists(k.dir / "frame_000.dds", ec)) {
				logger::warn("[VolumetricFire] {}: no frames, skipped", name);
				continue;
			}
			if (k.hasAux && !std::filesystem::exists(k.dir / "aux_000.dds", ec)) {
				logger::warn("[VolumetricFire] {}: \"aux\" declared but no aux_000.dds: drawn without velocity and fuel", name);
				k.hasAux = false;
			}
			if (k.hasColour && !std::filesystem::exists(k.dir / "colour_000.dds", ec)) {
				logger::warn("[VolumetricFire] {}: \"colour\" declared but no colour_000.dds: drawn with its gradient", name);
				k.hasColour = false;
			}
			if (k.hasAux || k.hasColour || k.turbulence > 0.0f || k.blackbody)
				logger::info("[VolumetricFire] kind {}: {}{}{}{}", name, k.hasAux ? std::format("velocity / fuel channel (velocity max {:.1f} voxels/s), ", k.velocityMax) : std::string{},
					k.hasColour ? "colour channel, " : "", k.blackbody ? std::format("blackbody colour {:.0f}..{:.0f} K, ", k.kelvin.x, k.kelvin.y) : std::string{},
					k.turbulence > 0.0f ? std::format("tip turbulence {:.1f} voxels at {:.1f}-voxel cells{}", k.turbulence, k.turbulenceScale, k.hasAux && k.velocityMax > 0.0f ? ", carried along the velocity" : ", scrolled upward") : std::string{ "no turbulence" });
			logger::info("[VolumetricFire] kind {}: {} frames at {} fps, loaded while a fire of this kind is in range; flames {:.2f}..{:.2f} of the box height", name, k.frameCount, k.fps, k.flameBase, k.flameTop);
			addKind(std::move(k), dirPack);
		} catch (const std::exception& e) {
			logger::error("[VolumetricFire] {}: {}", jsonPath.string(), e.what());
		}
	}
	logger::info("[VolumetricFire] {} kind(s) installed", kinds.size());
}

namespace
{
	// a kind's frames, read and created on a worker thread (the device is free-threaded); empty frames = a baked frame
	// failed. The optional channels follow the frames: aux_### (velocity, fuel) then colour_###, each a_count long; an
	// optional channel with a frame missing is dropped whole and the kind drawn without it
	VolumetricFire::Kind::Loaded LoadFrames(std::filesystem::path a_dir, int a_count, std::string a_name, bool a_aux, bool a_colour)
	{
		VolumetricFire::Kind::Loaded out;
		auto& frames = out.frames;
		frames.reserve(a_count * (1 + a_aux + a_colour));
		// one set of a_count frames appended; false (and nothing appended) when a frame is missing
		auto loadSet = [&](const char* a_set, bool a_optional) {
			const size_t start = frames.size();
			for (int i = 0; i < a_count; i++) {
				if (stopping)
					return false;
				auto srv = LoadVolume(a_dir / std::format("{}_{:03d}.dds", a_set, i));
				if (!srv) {
					logger::warn("[VolumetricFire] {}: {}_{:03d}.dds missing or not a 3D texture: {}", a_name, a_set, i,
						a_optional ? std::format("drawn without the {} channel", a_set) : std::string("the kind is not drawn"));
					frames.resize(start);
					return false;
				}
				Util::SetResourceName(srv.get(), "VolumetricFire::%s %s %d", a_name.c_str(), a_set, i);
				frames.push_back(std::move(srv));
			}
			return true;
		};
		if (!loadSet("frame", false))
			return {};
		out.aux = a_aux && loadSet("aux", true);
		out.colour = a_colour && loadSet("colour", true);
		if (stopping)
			return {};
		return out;
	}
}

bool VolumetricFire::KindReady(uint32_t a_kind)
{
	if (a_kind >= kinds.size())
		return false;
	auto& k = kinds[a_kind];
	k.lastWanted = frameIndex;
	k.lastWantedAt = std::chrono::steady_clock::now();
	if (k.translated || !k.frames.empty())
		return true;
	if (!k.pending.valid()) {
		if (!k.failed && !stopping) {
			static const bool atExit = [] { return std::atexit([] { stopping = true; }) == 0; }();
			(void)atExit;
			try {
				k.pending = std::async(std::launch::async, LoadFrames, k.dir, k.frameCount, k.name, k.hasAux, k.hasColour);
			} catch (const std::exception& e) {
				logger::error("[VolumetricFire] kind {}: the frame loader did not start ({}): fires of this kind keep their mesh flames", k.name, e.what());
				k.failed = true;
			}
		}

		return false;
	}
	if (k.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		return false;
	Kind::Loaded result;
	try {
		result = k.pending.get();
	} catch (const std::exception& e) {
		logger::error("[VolumetricFire] kind {}: loading the frames failed ({}): fires of this kind keep their mesh flames", k.name, e.what());
	}
	if (result.frames.empty()) {
		k.failed = true;
		return false;
	}
	k.frames = std::move(result.frames);
	k.hasAux = result.aux;
	k.hasColour = result.colour;
	k.bytes = 0;
	for (auto& srv : k.frames) {
		winrt::com_ptr<ID3D11Resource> res;
		srv->GetResource(res.put());
		k.bytes += Util::ResourceBytes(res.get());
	}
	size_t resident = 0;
	for (auto& o : kinds)
		resident += o.frames.empty() ? 0 : o.bytes;
	logger::info("[VolumetricFire] kind {} loaded: {} frames, {:.1f} MB of video memory ({:.1f} MB resident in all)", k.name, k.frames.size(), k.bytes / 1048576.0, resident / 1048576.0);
	// the look as drawn: the kind's values with the settings applied (per source cm; Intensity before a fire's own gain)
	logger::info("[VolumetricFire] kind {} effective look: Emission {:.4f}, Intensity {:.3f}, FlameAbsorb {:.4f}, CoolAbsorb {:.4f} (CoolLo {:.2f}, CoolHi {:.2f}), SmokeAbsorb {:.3f}, {}",
		k.name, k.p[0].y, k.p[0].w * settings.Intensity, k.p[3].w * settings.FlameOpacity, k.cool.x * settings.FlameOpacity * settings.DarkShading, k.cool.y, k.cool.z, k.p[3].x,
		k.plain ? std::string("plain look (no top fade, cool tint, hot core or card tint)") : std::format("top fade from {:.2f}, hot core {:.2f}, highlight {:.2f}", settings.TopFade, settings.CoreBoost, settings.Highlight));
	return true;
}

// a kind no fire has wanted for kReleaseFrames (every kind when a_idleOnly is false) gives its video memory back
void VolumetricFire::ReleaseKinds(bool a_idleOnly)
{
	for (auto& k : kinds) {
		if (a_idleOnly && (frameIndex - k.lastWanted < kReleaseFrames || std::chrono::steady_clock::now() - k.lastWantedAt < kReleaseSeconds))
			continue;
		if (k.pending.valid() && k.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
			try {
				k.pending.get();  // a finished load nobody wants any more
			} catch (const std::exception& e) {
				logger::error("[VolumetricFire] kind {}: loading the frames failed ({})", k.name, e.what());
			}
		}
		if (k.frames.empty())
			continue;
		logger::info("[VolumetricFire] kind {} released ({:.1f} MB)", k.name, k.bytes / 1048576.0);
		k.frames.clear();
		k.bytes = 0;
	}
}

namespace
{
	// a reference that should not burn: disabled, deleted, or marked for deletion (a removed placed campfire stays loaded)
	bool Gone(const RE::TESObjectREFR* a_ref)
	{
		return !a_ref || a_ref->IsDisabled() || a_ref->IsDeleted() || a_ref->IsMarkedForDeletion();
	}

	bool ContainsAny(const std::string& a_s, const std::vector<std::string>& a_patterns)
	{
		for (auto& p : a_patterns) {
			if (!p.empty() && a_s.find(p) != std::string::npos)
				return true;
		}
		return false;
	}

	std::string JoinList(const std::vector<std::string>& a_list)
	{
		std::string out;
		for (auto& item : a_list)
			out += (out.empty() ? "" : ",") + item;
		return out;
	}

	std::vector<std::string> SplitList(const char* a_value)
	{
		std::vector<std::string> out;
		if (!a_value)
			return out;
		std::stringstream ss(a_value);
		std::string item;
		while (std::getline(ss, item, ',')) {
			item.erase(0, item.find_first_not_of(" \t"));
			item.erase(item.find_last_not_of(" \t") + 1);
			if (!item.empty())
				out.push_back(Lower(item));
		}
		return out;
	}

	// the cards' union bound and what it maps to: a fire may be long (a hearth, a pit) and is then cut into tiles
	struct Footprint
	{
		RE::NiPoint3 lo{ FLT_MAX, FLT_MAX, FLT_MAX }, hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
		int tiles = 1;
		bool alongX = true;
		float width = 1.0f, length = 1.0f, height = 1.0f;
	};

	Footprint Measure(const std::vector<RE::NiAVObject*>& a_cards, float a_tileRatio, int a_maxTiles)
	{
		Footprint f;
		std::vector<float> radii;
		for (auto& card : a_cards)
			radii.push_back(card->worldBound.radius);
		std::sort(radii.begin(), radii.end());
		const float limit = radii.empty() ? FLT_MAX : 2.5f * radii[radii.size() / 2];
		for (auto& card : a_cards) {
			const auto& b = card->worldBound;
			if (b.radius > limit)
				continue;
			f.lo = { std::min(f.lo.x, b.center.x - b.radius), std::min(f.lo.y, b.center.y - b.radius), std::min(f.lo.z, b.center.z - b.radius) };
			f.hi = { std::max(f.hi.x, b.center.x + b.radius), std::max(f.hi.y, b.center.y + b.radius), std::max(f.hi.z, b.center.z + b.radius) };
		}
		const float ex = std::max(f.hi.x - f.lo.x, 1.0f), ey = std::max(f.hi.y - f.lo.y, 1.0f);
		f.alongX = ex >= ey;
		f.length = std::max(ex, ey);
		f.width = std::min(ex, ey);
		f.height = std::max(f.hi.z - f.lo.z, 1.0f);
		if (f.length > a_tileRatio * f.width)
			f.tiles = std::clamp(static_cast<int>(std::round(f.length / f.width)), 2, std::max(a_maxTiles, 2));
		return f;
	}
}

void VolumetricFire::LoadDetection()
{
	detection = {};
	const std::filesystem::path path = "Data\\Shaders\\VolumetricFire\\Detection.ini";
	std::error_code ec;
	if (!std::filesystem::exists(path, ec)) {
		logger::info("[VolumetricFire] no Detection.ini: built-in flame detection");
		return;
	}
	CSimpleIniA ini;
	ini.SetUnicode();
	if (ini.LoadFile(path.string().c_str()) < 0) {
		logger::warn("[VolumetricFire] Detection.ini unreadable: built-in flame detection");
		return;
	}
	if (auto v = SplitList(ini.GetValue("Detection", "FlameTextures", nullptr)); !v.empty())
		detection.flameTextures = v;
	if (auto v = SplitList(ini.GetValue("Detection", "Ignore", nullptr)); !v.empty())
		detection.ignore = v;
	if (auto v = SplitList(ini.GetValue("Detection", "FlameNames", nullptr)); !v.empty())
		detection.flameNames = v;
	if (auto v = SplitList(ini.GetValue("Detection", "IgnoreNames", nullptr)); !v.empty())
		detection.ignoreNames = v;
	if (auto v = SplitList(ini.GetValue("Detection", "IgnoreTextures", nullptr)); !v.empty())
		detection.ignoreTextures = v;
	if (auto v = SplitList(ini.GetValue("Detection", "FuelNames", nullptr)); !v.empty())
		detection.fuelNames = v;
	if (auto v = SplitList(ini.GetValue("Detection", "SmallFires", nullptr)); !v.empty())
		detection.smallPatterns = v;
	detection.scrollerRule = ini.GetBoolValue("Detection", "ScrollerRule", detection.scrollerRule);
	detection.minFlameHeight = static_cast<float>(ini.GetDoubleValue("Detection", "MinFlameHeight", detection.minFlameHeight));
	detection.tileRatio = static_cast<float>(ini.GetDoubleValue("Detection", "TileRatio", detection.tileRatio));
	detection.maxTiles = static_cast<int>(ini.GetLongValue("Detection", "MaxTiles", detection.maxTiles));
	if (auto v = SplitList(ini.GetValue("Kinds", "Hearth", nullptr)); !v.empty())
		detection.hearthPatterns = v;
	detection.hearthRatio = static_cast<float>(ini.GetDoubleValue("Kinds", "HearthRatio", detection.hearthRatio));
	detection.smallHeightPerRadius = static_cast<float>(ini.GetDoubleValue("Kinds", "SmallHeightPerRadius", detection.smallHeightPerRadius));
	detection.debugBoxes = ini.GetBoolValue("Detection", "DebugBoxes", detection.debugBoxes);
	detection.gpuSpikeLog = static_cast<float>(ini.GetDoubleValue("Detection", "GpuSpikeLog", detection.gpuSpikeLog));
	detection.coverOverlap = static_cast<float>(ini.GetDoubleValue("Detection", "CoverOverlap", detection.coverOverlap));
	CSimpleIniA::TNamesDepend keys;
	if (ini.GetAllKeys("Overrides", keys)) {
		for (auto& k : keys) {
			auto values = SplitList(ini.GetValue("Overrides", k.pItem, ""));
			float2 gs{ 1.0f, 1.0f };
			auto number = [&](size_t a_i, float a_default) {
				if (values.size() <= a_i)
					return a_default;
				char* end = nullptr;
				const float v = std::strtof(values[a_i].c_str(), &end);
				if (end == values[a_i].c_str() || !std::isfinite(v)) {
					logger::warn("[VolumetricFire] Detection.ini [Overrides] {}: '{}' is not a number, {} used", k.pItem, values[a_i], a_default);
					return a_default;
				}
				return std::clamp(v, 0.0f, 8.0f);
			};
			gs.x = number(0, 1.0f);
			gs.y = number(1, 1.0f);
			detection.overrides.emplace_back(Lower(k.pItem), gs);
		}
	}
	// the numbers inside what the code can use (a typo never makes every fire a thousand tiles or none a fire)
	const Detection d{};
	detection.minFlameHeight = Clamped(detection.minFlameHeight, 0.0f, 1000.0f, d.minFlameHeight);
	detection.tileRatio = Clamped(detection.tileRatio, 1.0f, 100.0f, d.tileRatio);
	detection.maxTiles = std::clamp(detection.maxTiles, 1, kMaxCopies);
	detection.hearthRatio = Clamped(detection.hearthRatio, 0.5f, 100.0f, d.hearthRatio);
	detection.smallHeightPerRadius = Clamped(detection.smallHeightPerRadius, 0.1f, 4.0f, d.smallHeightPerRadius);
	detection.coverOverlap = Clamped(detection.coverOverlap, 0.0f, 1.0f, d.coverOverlap);
	detection.gpuSpikeLog = Clamped(detection.gpuSpikeLog, 0.0f, 1000.0f, 0.0f);

	logger::info("[VolumetricFire] Detection.ini: {} flame texture patterns, {} ignore patterns, {} overrides, scroller rule {}",
		detection.flameTextures.size(), detection.ignore.size(), detection.overrides.size(), detection.scrollerRule);
}

// a row's match keys and how rows from several sources merge (docs/volumetric-fire/packs.md, "Several packs"):
//   sources, each with a priority: Data\Shaders\VolumetricFire\FireMeshes.json (the default pack, 0), every
//   Data\Shaders\VolumetricFire\Packs\<Pack>\ (manifest.json "priority", default 0), every Data\*_VFIRE.json / *_VFIRE.ini
//   (drop-in layers, default 1000, their rows patches by default) and SKSE messages from other plugins (default 1000)
//   per match key the rows are kept best first: higher priority, then the pack whose name sorts last; a full row replaces,
//   a patch row ("patch": true) changes only the keys it sets on whatever full row wins
// All of it happens at load (and when another plugin sends rows): nothing per frame
namespace
{
	enum RowField : uint32_t
	{
		kFieldFire = 1,
		kFieldKind = 2,
		kFieldSuppress = 4,
		kFieldVolumes = 8,
		kFieldMeasure = 16,
		kFieldLook = 32,
		kFieldGain = 64,
		kFieldAnchor = 128,
		kFieldBlend = 256,
		kFieldFuelNames = 512,
	};

	bool Better(const VolumetricFire::TableRow& a, const VolumetricFire::TableRow& b)
	{
		return a.priority != b.priority ? a.priority > b.priority : a.pack > b.pack;
	}

	// "Plugin.esp|0x01ABCD" / "Plugin.esp|1abcd": the plugin and the FormID without its load-order byte(s) (light plugins: the
	// last three digits)
	bool SplitFormKey(const std::string& a_key, std::string& a_plugin, RE::FormID& a_id)
	{
		const auto bar = a_key.rfind('|');
		if (bar == std::string::npos || bar == 0 || bar + 1 >= a_key.size())
			return false;
		a_plugin = a_key.substr(0, bar);
		const std::string digits = a_key.substr(bar + 1);
		char* end = nullptr;
		const unsigned long id = std::strtoul(digits.c_str(), &end, 16);
		if (end != digits.c_str() + digits.size())
			return false;
		a_id = static_cast<RE::FormID>(id) & 0xFFFFFF;
		return true;
	}
}

// one row: false = not a usable row (logged, skipped - the rest of the file still loads)
bool VolumetricFire::ReadRow(const json& a_j, const std::string& a_where, TableRow& row)
{
	if (!a_j.is_object()) {
		logger::warn("[VolumetricFire] {}: a row is not an object, skipped", a_where);
		return false;
	}
	if (auto sig = a_j.find("signature"); sig != a_j.end()) {
		const std::string text = sig->is_string() ? sig->get<std::string>() : std::string{};
		char* end = nullptr;
		const unsigned long value = std::strtoul(text.c_str(), &end, 16);
		if (text.empty() || end != text.c_str() + text.size()) {
			logger::warn("[VolumetricFire] {}: signature '{}' is not 8 hex digits, row skipped", a_where, sig->dump());
			return false;
		}
		row.signature = static_cast<uint32_t>(value);
		row.anySignature = false;
	}
	row.patch = GetBool(a_j, "patch", row.patch);
	if (a_j.contains("kind"))
		row.fields |= kFieldKind;
	if (a_j.contains("suppress"))
		row.fields |= kFieldSuppress;
	if (a_j.contains("measure"))
		row.fields |= kFieldMeasure;
	if (a_j.contains("fire"))
		row.fields |= kFieldFire;
	if (a_j.contains("gain"))
		row.fields |= kFieldGain;
	if (a_j.contains("anchor"))
		row.fields |= kFieldAnchor;
	// "anchor": "table" (the volumes as written) or "fuel" (placed on the fuel shapes of the loaded 3D, once)
	if (const std::string anchor = Lower(GetString(a_j, "anchor", row.anchorFuel ? "fuel" : "table")); anchor == "fuel" || anchor == "table")
		row.anchorFuel = anchor == "fuel";
	else
		logger::warn("[VolumetricFire] {}: anchor '{}' unknown (table or fuel): {}", a_where, anchor, row.anchorFuel ? "fuel" : "table");
	if (auto names = a_j.find("fuelNames"); names != a_j.end() && names->is_array()) {
		row.fields |= kFieldFuelNames;  // an empty list too: back to Detection.ini FuelNames
		for (auto& n : *names) {
			if (n.is_string() && !n.get<std::string>().empty())
				row.fuelNames.push_back(Lower(n.get<std::string>()));
		}
	}
	if (a_j.contains("blend")) {
		row.blend = std::clamp(Get(a_j, "blend", row.blend), 0.0f, 2.0f);
		row.fields |= kFieldBlend;
	}
	row.kind = GetString(a_j, "kind");
	row.suppress = GetBool(a_j, "suppress", false);
	row.measure = GetBool(a_j, "measure", false);
	row.gain = Clamped(Get(a_j, "gain", 1.0f), 0.0f, 8.0f, 1.0f);
	// which fire draws it, one word: "translated" (its own flame, the default) or "defaultfire" (the Default Fire)
	const std::string fire = Lower(GetString(a_j, "fire", "translated"));
	if (fire != "translated" && fire != "defaultfire")
		logger::warn("[VolumetricFire] {}: fire '{}' unknown (translated or defaultfire): translated", a_where, fire);
	row.defaultFire = fire == "defaultfire";
	// only in these cells / worldspaces (editor IDs), when given
	if (auto cells = a_j.find("cells"); cells != a_j.end() && cells->is_array()) {
		for (auto& c : *cells) {
			if (c.is_string())
				row.cells.push_back(Lower(c.get<std::string>()));
		}
	}
	if (auto vols = a_j.find("volumes"); vols != a_j.end() && vols->is_array()) {
		row.fields |= kFieldVolumes;
		for (auto& v : *vols) {
			TableVolume tv;
			tv.offset = Get3(v, "offset", tv.offset);
			tv.size = Get3(v, "size", tv.size);
			tv.yaw = Get(v, "yaw", tv.yaw);
			tv.gain = Clamped(Get(v, "gain", tv.gain), 0.0f, 8.0f, 1.0f);
			tv.phase = Get(v, "phase", tv.phase);
			// a volume as large as a house is a typo, not a fire (and would be marched across the whole screen): skipped
			const bool sized = tv.size.x >= 0.0f && tv.size.y >= 0.0f && tv.size.z > 0.0f && std::max({ tv.size.x, tv.size.y, tv.size.z }) <= 2048.0f;
			if (sized && std::abs(tv.offset.x) < 1e5f && std::abs(tv.offset.y) < 1e5f && std::abs(tv.offset.z) < 1e5f)
				row.volumes.push_back(tv);
			else
				logger::warn("[VolumetricFire] {}: a volume with no height or out of range, skipped", a_where);
		}
	}
	// the translated look: the main card, and its "second" (the haze / glow card under it)
	auto readLayer = [](const json& a_l, LookLayer& a_out) {
		auto get4 = [&](const char* a_key, float4 a_default) {
			float v[4];
			return GetN(a_l, a_key, v, 4) ? float4{ v[0], v[1], v[2], v[3] } : a_default;
		};
		auto get2 = [&](const char* a_key, float2 a_default) {
			float v[2];
			return GetN(a_l, a_key, v, 2) ? float2{ v[0], v[1] } : a_default;
		};
		a_out.texture = Lower(GetString(a_l, "tex"));
		a_out.palette = Lower(GetString(a_l, "pal"));
		const float2 u = get2("u", { 0.0f, 1.0f }), v = get2("v", { 0.0f, 1.0f });
		a_out.window = { u.x, u.y, v.x, v.y };
		a_out.period = Get(a_l, "period", a_out.period);
		if (std::abs(a_out.period) < 0.05f || std::abs(a_out.period) > 1000.0f)
			a_out.period = 4.267f;
		a_out.alpha = get4("alpha", a_out.alpha);
		a_out.red = get4("red", a_out.red);
		a_out.aspect = std::clamp(Get(a_l, "aspect", a_out.aspect), 0.2f, 3.0f);
		a_out.mult = Clamped(Get(a_l, "mult", a_out.mult), 0.0f, 64.0f, 1.0f);
		const float4 base = get4("base", { 1.0f, 1.0f, 1.0f, 1.0f });
		a_out.baseRed = base.x;
		a_out.baseAlpha = base.w;
		a_out.particles = GetString(a_l, "source") == "particles";
		return !a_out.texture.empty() && !a_out.palette.empty();
	};
	if (auto look = a_j.find("look"); look != a_j.end() && look->is_object()) {
		row.fields |= kFieldLook;
		if (readLayer(*look, row.look[0])) {
			row.lookLayers = 1;
			if (auto second = look->find("second"); second != look->end() && second->is_object() && readLayer(*second, row.look[1]))
				row.lookLayers = 2;
		} else
			logger::warn("[VolumetricFire] {}: look without tex and pal: drawn with a baked kind", a_where);
	}
	return true;
}

void VolumetricFire::AddRow(std::unordered_map<std::string, Rows>& a_map, const std::string& a_key, TableRow&& a_row)
{
	auto& list = a_map[a_key];
	list.insert(std::upper_bound(list.begin(), list.end(), a_row, [](const TableRow& a, const TableRow& b) { return Better(a, b); }), std::move(a_row));
}

// one table (a pack's FireMeshes.json, a drop-in's json, a plugin's message): its rows under every key it uses
void VolumetricFire::AddRows(const json& j, const std::string& a_source, const std::string& a_pack, int a_priority, bool a_patch, bool a_anchorFuel, float a_blend)
{
	if (const int format = GetInt(j, "format", 1); format > kTableFormat)
		logger::warn("[VolumetricFire] {}: format {} is newer than this build reads ({}): keys it does not know are ignored", a_source, format, kTableFormat);
	size_t added = 0, skipped = 0;
	auto read = [&](const json& a_r, const std::string& a_where, TableRow& a_row) {
		a_row.priority = a_priority;
		a_row.pack = a_pack;
		a_row.patch = a_patch;
		a_row.anchorFuel = a_anchorFuel;
		a_row.blend = a_blend;
		if (ReadRow(a_r, std::format("{} {}", a_source, a_where), a_row)) {
			added++;
			return true;
		}
		skipped++;
		return false;
	};
	if (auto meshes = j.find("meshes"); meshes != j.end() && meshes->is_object()) {
		for (auto& [model, rows] : meshes->items()) {
			const json one = json::array({ rows });
			for (auto& r : rows.is_array() ? rows : one) {
				TableRow row;
				if (read(r, std::format("mesh '{}'", model), row)) {
					const std::string key = Lower(model) + (row.anySignature ? "|*" : std::format("|{:08x}", row.signature));
					AddRow(meshRows, key, std::move(row));
				}
			}
		}
	}
	// references and base objects by plugin and FormID: resolved to load-order FormIDs once the plugins are loaded
	for (const char* section : { "references", "bases" }) {
		auto it = j.find(section);
		if (it == j.end() || !it->is_object())
			continue;
		for (auto& [key, r] : it->items()) {
			std::string plugin;
			RE::FormID id = 0;
			TableRow row;
			if (!SplitFormKey(key, plugin, id)) {
				logger::warn("[VolumetricFire] {} {} '{}': not 'Plugin.esp|formid', skipped", a_source, section, key);
				skipped++;
			} else if (read(r, std::format("{} '{}'", section, key), row))
				unresolved.push_back({ section[0] == 'r', plugin, id, std::move(row) });
		}
	}
	for (auto [section, map] : { std::pair{ "keywords", &keywordRows }, std::pair{ "editorids", &editorRows } }) {
		auto it = j.find(section);
		if (it == j.end() || !it->is_object())
			continue;
		for (auto& [key, r] : it->items()) {
			TableRow row;
			if (read(r, std::format("{} '{}'", section, key), row))
				AddRow(*map, Lower(key), std::move(row));
		}
	}
	logger::info("[VolumetricFire] {} (pack '{}', priority {}{}): {} row(s){}", a_source, a_pack, a_priority, a_patch ? ", patches" : "", added,
		skipped ? std::format(", {} skipped (see the warnings above)", skipped) : std::string{});
}

namespace
{
	json ReadJsonFile(const std::filesystem::path& a_path)
	{
		std::ifstream file(a_path);
		if (!file.good())
			return json();
		json j = json::parse(file, nullptr, false, true);
		if (j.is_discarded() || !j.is_object()) {
			logger::warn("[VolumetricFire] {} is not valid JSON (an object at the top): ignored", a_path.string());
			return json();
		}
		return j;
	}

	// a *_VFIRE.ini line: "<key type>:<key> = fire:defaultfire, kind:Campfire, gain:0.8, suppress, cells:A;B" as the json row
	// it stands for (key types: mesh, ref, base, keyword, editorid)
	bool IniRow(const std::string& a_value, json& a_row)
	{
		a_row = json::object();
		std::stringstream ss(a_value);
		std::string item;
		while (std::getline(ss, item, ',')) {
			item.erase(0, item.find_first_not_of(" \t"));
			item.erase(item.find_last_not_of(" \t") + 1);
			if (item.empty())
				continue;
			const auto colon = item.find(':');
			const std::string name = Lower(item.substr(0, colon));
			const std::string value = colon == std::string::npos ? std::string{} : item.substr(colon + 1);
			if (name == "suppress")
				a_row["suppress"] = value.empty() || Lower(value) == "true";
			else if (name == "measure")
				a_row["measure"] = value.empty() || Lower(value) == "true";
			else if (name == "fire" || name == "kind")
				a_row[name] = value;
			else if (name == "gain") {
				char* end = nullptr;
				const float g = std::strtof(value.c_str(), &end);
				if (end == value.c_str())
					return false;
				a_row["gain"] = g;
			} else if (name == "cells") {
				json cells = json::array();
				std::stringstream cs(value);
				std::string cell;
				while (std::getline(cs, cell, ';'))
					cells.push_back(cell);
				a_row["cells"] = cells;
			} else
				return false;
		}
		return true;
	}
}

void VolumetricFire::LoadTable()
{
	std::lock_guard tableGuard(tableLock);
	meshRows.clear();
	refRows.clear();
	baseRows.clear();
	keywordRows.clear();
	editorRows.clear();
	unresolved.clear();
	std::error_code ec;
	// the default pack: Data\Shaders\VolumetricFire\FireMeshes.json
	const std::filesystem::path root = "Data\\Shaders\\VolumetricFire";
	if (json j = ReadJsonFile(root / "FireMeshes.json"); j.is_object())
		AddRows(j, "FireMeshes.json", "(default)", 0, false);
	else
		logger::info("[VolumetricFire] no FireMeshes.json: every fire without a pack's row is measured from its flame cards");
	// packs side by side: Packs\<Pack>\manifest.json + FireMeshes.json
	for (auto& pack : packs) {
		if (json j = ReadJsonFile(pack.dir / "FireMeshes.json"); j.is_object())
			AddRows(j, std::format("Packs\\{}\\FireMeshes.json", pack.folder), pack.name, pack.priority, false, pack.anchorFuel, pack.blend);
	}
	// drop-in layers anywhere in Data's top folder: <anything>_VFIRE.json / <anything>_VFIRE.ini, in name order
	std::vector<std::filesystem::path> dropIns;
	for (std::filesystem::directory_iterator it("Data", ec), end; !ec && it != end; it.increment(ec)) {
		const std::string name = Lower(it->path().filename().string());
		if (it->is_regular_file(ec) && (name.ends_with("_vfire.json") || name.ends_with("_vfire.ini")))
			dropIns.push_back(it->path());
	}
	std::sort(dropIns.begin(), dropIns.end());
	for (auto& path : dropIns) {
		const std::string file = path.filename().string();
		const std::string stem = file.substr(0, Lower(file).rfind("_vfire"));
		if (Lower(file).ends_with(".json")) {
			if (json j = ReadJsonFile(path); j.is_object())
				AddRows(j, file, GetString(j, "name", stem), GetInt(j, "priority", 1000), GetBool(j, "patch", true));
			continue;
		}
		CSimpleIniA ini;
		ini.SetUnicode();
		ini.SetMultiKey(true);
		if (ini.LoadFile(path.string().c_str()) < 0) {
			logger::warn("[VolumetricFire] {} unreadable: ignored", file);
			continue;
		}
		json j = json::object();
		for (const char* section : { "meshes", "references", "bases", "keywords", "editorids" })
			j[section] = json::object();
		CSimpleIniA::TNamesDepend keys;
		ini.GetAllKeys("Rows", keys);
		keys.sort(CSimpleIniA::Entry::LoadOrder());
		for (auto& k : keys) {
			const std::string key = k.pItem;
			const auto colon = key.find(':');
			const std::string type = colon == std::string::npos ? std::string{} : Lower(key.substr(0, colon));
			static const std::unordered_map<std::string, const char*> kSections{ { "mesh", "meshes" }, { "ref", "references" }, { "base", "bases" },
				{ "keyword", "keywords" }, { "editorid", "editorids" } };
			json row;
			const auto section = kSections.find(type);
			if (section == kSections.end() || !IniRow(ini.GetValue("Rows", k.pItem, ""), row)) {
				logger::warn("[VolumetricFire] {} [Rows] '{}': not '<mesh|ref|base|keyword|editorid>:<key> = fire:..., kind:..., gain:..., suppress, cells:A;B', skipped", file, key);
				continue;
			}
			j[section->second][key.substr(colon + 1)] = row;
		}
		AddRows(j, file, ini.GetValue("General", "Name", stem.c_str()), static_cast<int>(ini.GetLongValue("General", "Priority", 1000)), ini.GetBoolValue("General", "Patch", true));
	}
	// rows other plugins sent (SKSE messages), kept for every reload
	{
		std::lock_guard lock(apiLock);
		for (auto& m : apiMessages) {
			json j = json::parse(m.text, nullptr, false, true);
			if (j.is_discarded() || !j.is_object()) {
				logger::warn("[VolumetricFire] rows from plugin '{}': not a JSON object, ignored", m.sender);
				continue;
			}
			AddRows(j, std::format("rows from plugin '{}'", m.sender), GetString(j, "name", m.sender), GetInt(j, "priority", 1000), GetBool(j, "patch", true));
		}
	}
	if (dataLoaded)
		ResolveKeys();
}

// references and base objects to load-order FormIDs (plugins loaded): a key whose plugin is not loaded is left out, logged once
void VolumetricFire::ResolveKeys()
{
	std::lock_guard tableGuard(tableLock);
	auto handler = RE::TESDataHandler::GetSingleton();
	if (!handler)
		return;
	size_t missing = 0;
	for (auto& u : unresolved) {
		const RE::FormID id = handler->LookupFormID(u.id, u.plugin);
		if (!id) {
			if (missing++ < 20)
				logger::info("[VolumetricFire] {} {}|{:06X} ({}): not in the load order, its row is unused", u.reference ? "reference" : "base", u.plugin, u.id, u.row.pack);
			continue;
		}
		auto& list = (u.reference ? refRows : baseRows)[id];
		list.insert(std::upper_bound(list.begin(), list.end(), u.row, [](const TableRow& a, const TableRow& b) { return Better(a, b); }), u.row);
	}
	unresolved.clear();
	logger::info("[VolumetricFire] rows by key: {} mesh, {} reference, {} base, {} keyword, {} editor ID{}", meshRows.size(), refRows.size(), baseRows.size(), keywordRows.size(), editorRows.size(),
		missing ? std::format("; {} key(s) not in the load order", missing) : std::string{});
}

// another plugin's rows (SKSE message, type 'VFIR', data = a JSON table as a _VFIRE.json); kept and merged on the render thread
void VolumetricFire::OnMessage(SKSE::MessagingInterface::Message* a_message)
{
	auto self = &globals::features::volumetricFire;
	if (!a_message || a_message->type != kMessageRows || !a_message->data)
		return;
	std::lock_guard lock(self->apiLock);
	self->apiMessages.push_back({ a_message->sender ? a_message->sender : "?", std::string(static_cast<const char*>(a_message->data), a_message->dataLen) });
	self->apiDirty = true;
	logger::info("[VolumetricFire] rows received from plugin '{}' ({} bytes)", a_message->sender ? a_message->sender : "?", a_message->dataLen);
}

void VolumetricFire::Load()
{
	if (auto messaging = SKSE::GetMessagingInterface())
		messaging->RegisterListener(nullptr, OnMessage);  // any plugin
}

// the row for one reference, from what the game has now (its current base - after Base Object Swapper or a record patch -
// and that base's model): the most specific full row (reference, base, editor ID, keyword, model + signature, model) whose
// cells match, then every matching patch in priority order. a_from names the winning pack and the ones it beat (logged)
std::optional<VolumetricFire::TableRow> VolumetricFire::FindRow(RE::TESObjectREFR* a_ref, const std::string& a_model, uint32_t a_signature, std::string& a_from) const
{
	a_from.clear();
	auto base = a_ref->GetBaseObject();
	std::string cellId, worldId;
	if (auto cell = a_ref->GetParentCell()) {
		cellId = Lower(cell->GetFormEditorID());
		if (auto world = cell->IsInteriorCell() ? nullptr : cell->GetRuntimeData().worldSpace)

			worldId = Lower(world->GetFormEditorID());
	}
	auto inCells = [&](const TableRow& r) {
		return r.cells.empty() || std::find(r.cells.begin(), r.cells.end(), cellId) != r.cells.end() || (!worldId.empty() && std::find(r.cells.begin(), r.cells.end(), worldId) != r.cells.end());
	};
	// every list that matches this reference, most specific first
	std::vector<const Rows*> lists;
	if (auto it = refRows.find(a_ref->GetFormID()); it != refRows.end())
		lists.push_back(&it->second);
	if (base) {
		if (auto it = baseRows.find(base->GetFormID()); it != baseRows.end())
			lists.push_back(&it->second);
		if (const char* edid = base->GetFormEditorID(); edid && *edid && !editorRows.empty()) {
			if (auto it = editorRows.find(Lower(edid)); it != editorRows.end())
				lists.push_back(&it->second);
		}
		if (auto keywords = base->As<RE::BGSKeywordForm>(); keywords && !keywordRows.empty()) {
			std::vector<const Rows*> byKeyword;
			keywords->ForEachKeyword([&](RE::BGSKeyword* a_kw) {
				if (const char* kw = a_kw ? a_kw->GetFormEditorID() : nullptr; kw && *kw) {
					if (auto it = keywordRows.find(Lower(kw)); it != keywordRows.end())
						byKeyword.push_back(&it->second);
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			lists.insert(lists.end(), byKeyword.begin(), byKeyword.end());
		}
	}
	auto addModel = [&](const std::string& a_path) {
		const size_t before = lists.size();
		if (auto it = meshRows.find(std::format("{}|{:08x}", a_path, a_signature)); it != meshRows.end())
			lists.push_back(&it->second);
		if (auto it = meshRows.find(a_path + "|*"); it != meshRows.end())
			lists.push_back(&it->second);
		return lists.size() > before;
	};
	// PGPatcher's copies of a mesh (_pgpatcher_dups\<n>\<the mesh's own path>) take the original path's rows
	constexpr std::string_view kDups = "_pgpatcher_dups\\";
	if (!addModel(a_model) && a_model.starts_with(kDups)) {
		if (const auto cut = a_model.find('\\', kDups.size()); cut != std::string::npos)
			addModel(a_model.substr(cut + 1));
	}
	const TableRow* full = nullptr;
	const Rows* fullList = nullptr;
	for (auto* list : lists) {
		for (auto& r : *list) {
			if (!r.patch && inCells(r)) {
				full = &r;
				fullList = list;
				break;
			}
		}
		if (full)
			break;
	}
	std::vector<const TableRow*> patches;
	for (auto* list : lists) {
		for (auto& r : *list) {
			if (r.patch && inCells(r))
				patches.push_back(&r);
		}
	}
	if (!full && patches.empty())
		return std::nullopt;
	TableRow row = full ? *full : TableRow{};
	if (full) {
		a_from = std::format("pack '{}' (priority {})", full->pack, full->priority);
		std::string beaten;
		for (auto& r : *fullList) {
			if (&r != full && !r.patch)
				beaten += std::format("{}'{}' ({})", beaten.empty() ? "" : ", ", r.pack, r.priority);
		}
		if (!beaten.empty())
			a_from += " over " + beaten;
	} else
		row.measure = true;                                                                                                 // patches alone: placed from the mesh's own cards, as a fire with no row
	std::stable_sort(patches.begin(), patches.end(), [](const TableRow* a, const TableRow* b) { return Better(*b, *a); });  // lowest first: the highest has the last word
	for (auto* p : patches) {
		if (p->fields & kFieldFire)
			row.defaultFire = p->defaultFire;
		if (p->fields & kFieldKind)
			row.kind = p->kind;
		if (p->fields & kFieldSuppress)
			row.suppress = p->suppress;
		if (p->fields & kFieldMeasure)
			row.measure = p->measure;
		if (p->fields & kFieldGain)
			row.gain *= p->gain;
		// each of the three on its own: a patch that sets only "blend" keeps the winning row's anchor
		if (p->fields & kFieldAnchor)
			row.anchorFuel = p->anchorFuel;
		if (p->fields & kFieldBlend)
			row.blend = p->blend;
		if (p->fields & kFieldFuelNames)
			row.fuelNames = p->fuelNames;
		if (p->fields & kFieldVolumes) {
			row.volumes = p->volumes;
			row.measure = false;
		}
		if (p->fields & kFieldLook) {
			row.lookLayers = p->lookLayers;
			row.look[0] = p->look[0];
			row.look[1] = p->look[1];
		}
		a_from += std::format("{}patched by '{}' ({})", a_from.empty() ? "" : "; ", p->pack, p->priority);
	}
	return row;
}

// Packs/<folder>/manifest.json: {"name", "version", "format", "priority", "anchor"}; a pack with no manifest is named after
// its folder at priority 0. In folder name order (the tie rule then uses the names)
void VolumetricFire::ScanPacks()
{
	packs.clear();
	const std::filesystem::path root = "Data\\Shaders\\VolumetricFire\\Packs";
	std::error_code ec;
	for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
		if (!it->is_directory(ec))
			continue;
		Pack pack;
		pack.dir = it->path();
		pack.folder = pack.name = it->path().filename().string();
		if (json m = ReadJsonFile(pack.dir / "manifest.json"); m.is_object()) {
			pack.name = GetString(m, "name", pack.name);
			pack.version = GetString(m, "version");
			pack.priority = GetInt(m, "priority", 0);
			pack.anchorFuel = Lower(GetString(m, "anchor", "table")) == "fuel";
			pack.blend = std::clamp(Get(m, "blend", 0.3f), 0.0f, 2.0f);
			if (const int format = GetInt(m, "format", 1); format > kTableFormat)
				logger::warn("[VolumetricFire] pack '{}': format {} is newer than this build reads ({})", pack.name, format, kTableFormat);
		} else
			logger::info("[VolumetricFire] pack folder '{}' has no manifest.json: named after its folder, priority 0", pack.folder);
		logger::info("[VolumetricFire] pack '{}' {} (folder {}): priority {}{}", pack.name, pack.version, pack.folder, pack.priority, pack.anchorFuel ? ", anchor fuel" : "");
		packs.push_back(std::move(pack));
	}
	std::sort(packs.begin(), packs.end(), [](const Pack& a, const Pack& b) { return a.folder < b.folder; });
}

namespace
{
	// a shape's vertex positions (its own space) and triangles: the CPU copy where the game keeps one, else the GPU buffers
	// read back once through a staging copy - on the render thread, when a fire is classified (cached per model), never per
	// frame. False: no readable static geometry (skinned, dynamic, no position)
	bool ReadShape(RE::BSGeometry* a_geom, std::vector<RE::NiPoint3>& a_verts, std::vector<uint16_t>& a_indices)
	{
		auto* tri = a_geom->AsTriShape();
		if (!tri || netimmerse_cast<RE::BSDynamicTriShape*>(a_geom) || a_geom->GetGeometryRuntimeData().skinInstance)
			return false;
		auto* data = a_geom->GetGeometryRuntimeData().rendererData;
		const uint32_t vertexCount = tri->GetTrishapeRuntimeData().vertexCount;
		const uint32_t indexCount = 3u * tri->GetTrishapeRuntimeData().triangleCount;
		if (!data || vertexCount == 0 || indexCount == 0)
			return false;
		const uint64_t desc = *reinterpret_cast<const uint64_t*>(&data->vertexDesc);
		const uint32_t stride = static_cast<uint32_t>(desc & 0xF) * 4;  // the vertex size in dwords (nif vertex desc)
		// Skyrim SE keeps float positions (the layout's size with float positions = the stride); half floats only where the
		// flag says so and the stride is the smaller layout's
		auto layout = data->vertexDesc;
		const bool full = data->vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC) || layout.GetSize() == stride;
		const uint32_t at = data->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
		if (!data->vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride < at + (full ? 12u : 6u))
			return false;
		auto readBack = [](ID3D11Buffer* a_buffer, size_t a_size, std::vector<uint8_t>& a_out) {
			if (!a_buffer)
				return false;
			D3D11_BUFFER_DESC bd{};
			a_buffer->GetDesc(&bd);
			if (bd.ByteWidth < a_size)
				return false;
			bd.Usage = D3D11_USAGE_STAGING;
			bd.BindFlags = 0;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			bd.MiscFlags = 0;
			bd.StructureByteStride = 0;
			winrt::com_ptr<ID3D11Buffer> staging;
			if (FAILED(globals::d3d::device->CreateBuffer(&bd, nullptr, staging.put())))
				return false;
			auto context = globals::d3d::context;
			context->CopyResource(staging.get(), a_buffer);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)))
				return false;
			const auto* p = static_cast<const uint8_t*>(mapped.pData);
			a_out.assign(p, p + a_size);
			context->Unmap(staging.get(), 0);
			return true;
		};
		std::vector<uint8_t> vbytes, ibytes;
		const uint8_t* vsrc = data->rawVertexData;
		if (!vsrc) {
			if (!readBack(reinterpret_cast<::ID3D11Buffer*>(data->vertexBuffer), static_cast<size_t>(vertexCount) * stride, vbytes))
				return false;
			vsrc = vbytes.data();
		}
		const uint16_t* isrc = data->rawIndexData;
		if (!isrc) {
			if (!readBack(reinterpret_cast<::ID3D11Buffer*>(data->indexBuffer), indexCount * sizeof(uint16_t), ibytes))
				return false;
			isrc = reinterpret_cast<const uint16_t*>(ibytes.data());
		}
		a_verts.resize(vertexCount);
		for (uint32_t i = 0; i < vertexCount; i++) {
			const uint8_t* v = vsrc + static_cast<size_t>(i) * stride + at;
			if (full) {
				float f[3];
				std::memcpy(f, v, sizeof(f));
				a_verts[i] = { f[0], f[1], f[2] };
			} else {
				uint16_t h[3];
				std::memcpy(h, v, sizeof(h));
				a_verts[i] = { DirectX::PackedVector::XMConvertHalfToFloat(h[0]), DirectX::PackedVector::XMConvertHalfToFloat(h[1]), DirectX::PackedVector::XMConvertHalfToFloat(h[2]) };
			}
		}
		a_indices.assign(isrc, isrc + indexCount);
		for (auto& i : a_indices) {
			if (i >= vertexCount)
				return false;  // not this shape's buffer layout: not trusted
		}
		return true;
	}

	// the eigenvectors of a symmetric 3x3 (Jacobi rotations): columns of a_vec, sorted by a_val, largest first
	void Eigen3(double a_m[3][3], double a_vec[3][3], double a_val[3])
	{
		double v[3][3]{ { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
		for (int sweep = 0; sweep < 24; sweep++) {
			const double off = std::abs(a_m[0][1]) + std::abs(a_m[0][2]) + std::abs(a_m[1][2]);
			if (off < 1e-12)
				break;
			for (int p = 0; p < 2; p++) {
				for (int q = p + 1; q < 3; q++) {
					if (std::abs(a_m[p][q]) < 1e-15)
						continue;
					const double theta = (a_m[q][q] - a_m[p][p]) / (2.0 * a_m[p][q]);
					const double t = (theta >= 0 ? 1.0 : -1.0) / (std::abs(theta) + std::sqrt(theta * theta + 1.0));
					const double c = 1.0 / std::sqrt(t * t + 1.0), s = t * c;
					for (int k = 0; k < 3; k++) {
						const double mkp = a_m[k][p], mkq = a_m[k][q];
						a_m[k][p] = c * mkp - s * mkq;
						a_m[k][q] = s * mkp + c * mkq;
					}
					for (int k = 0; k < 3; k++) {
						const double mpk = a_m[p][k], mqk = a_m[q][k];
						a_m[p][k] = c * mpk - s * mqk;
						a_m[q][k] = s * mpk + c * mqk;
					}
					for (int k = 0; k < 3; k++) {
						const double vkp = v[k][p], vkq = v[k][q];
						v[k][p] = c * vkp - s * vkq;
						v[k][q] = s * vkp + c * vkq;
					}
				}
			}
		}
		int order[3]{ 0, 1, 2 };
		std::sort(order, order + 3, [&](int a, int b) { return a_m[a][a] > a_m[b][b]; });
		for (int i = 0; i < 3; i++) {
			a_val[i] = a_m[order[i]][order[i]];
			for (int k = 0; k < 3; k++)
				a_vec[k][i] = v[k][order[i]];
		}
	}

	// the closest points of two segments (a0-a1, b0-b1)
	void ClosestPoints(const RE::NiPoint3& a0, const RE::NiPoint3& a1, const RE::NiPoint3& b0, const RE::NiPoint3& b1, RE::NiPoint3& a_onA, RE::NiPoint3& a_onB)
	{
		const RE::NiPoint3 d1 = a1 - a0, d2 = b1 - b0, r = a0 - b0;
		const float a = d1.Dot(d1), e = d2.Dot(d2), f = d2.Dot(r);
		float s = 0.0f, t = 0.0f;
		if (a > 1e-6f && e > 1e-6f) {
			const float c = d1.Dot(r), b = d1.Dot(d2), denom = a * e - b * b;
			s = denom > 1e-6f ? std::clamp((b * f - c * e) / denom, 0.0f, 1.0f) : 0.0f;
			t = (b * s + f) / e;
			if (t < 0.0f)
				t = 0.0f, s = std::clamp(-c / a, 0.0f, 1.0f);
			else if (t > 1.0f)
				t = 1.0f, s = std::clamp((b - c) / a, 0.0f, 1.0f);
		}
		a_onA = a0 + d1 * s;
		a_onB = b0 + d2 * t;
	}
}

// "anchor": "fuel", once per model (and variant, and fuel name list): the fuel shapes' vertices in the model's own space,
// split into pieces (the triangles' connected parts, joined where their vertices coincide), the pieces that are not logs
// dropped (cards, embers, coals, stones, ash: by name, texture and shape), each log fitted as a cylinder (its long axis from
// the vertices' spread, its length, radius and how well a cylinder fits), and where the logs cross (the fire's core)
const VolumetricFire::FuelFit& VolumetricFire::FitFuel(const std::string& a_key, RE::NiAVObject* a_root, const std::vector<std::string>& a_names)
{
	if (auto it = fuelFits.find(a_key); it != fuelFits.end())
		return it->second;
	FuelFit fit;
	std::vector<std::string> dropped;
	const auto inverse = a_root->world.Invert();
	int shapes = 0, pieces = 0;
	static const std::vector<std::string> notLogNames = { "flame", "fire", "smoke", "glow", "ember", "spark", "card", "coal", "ash", "stone", "rock" };
	static const std::vector<std::string> notLogTextures = { "ember", "coal", "ash", "stone", "rock", "effects", "fxfire", "glow", "smoke" };
	static const std::vector<std::string> woodWords = { "log", "wood", "bark", "branch", "timber" };
	RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_geom) {
		const std::string name = Lower(a_geom->name.c_str());
		if (!ContainsAny(name, a_names))
			return RE::BSVisit::BSVisitControl::kContinue;
		shapes++;
		const bool woodName = ContainsAny(name, woodWords);
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(a_geom->GetGeometryRuntimeData().shaderProperty.get());
		std::string texture;
		if (lighting) {
			auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(lighting->material);
			if (const char* path = material && material->textureSet ? material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr)
				texture = Lower(path);
		}
		if (!lighting && !woodName) {  // a log drawn with an effect shader (a glowing burning log) stays: its shape decides
			dropped.push_back(std::format("{} (an effect card, not a lit mesh)", name));
			return RE::BSVisit::BSVisitControl::kContinue;
		}
		if (!woodName && (ContainsAny(name, notLogNames) || ContainsAny(texture, notLogTextures))) {
			dropped.push_back(std::format("{} (name / texture: not wood)", name));
			return RE::BSVisit::BSVisitControl::kContinue;
		}
		std::vector<RE::NiPoint3> verts;
		std::vector<uint16_t> indices;
		if (!ReadShape(a_geom, verts, indices)) {
			dropped.push_back(std::format("{} (vertices not readable)", name));
			return RE::BSVisit::BSVisitControl::kContinue;
		}
		// to the model's space: the shape's world transform, then the root's inverse
		for (auto& v : verts)
			v = inverse * (a_geom->world * v);
		// pieces: union-find over the triangles, and over vertices at the same spot (a log's UV seams split its vertices)
		std::vector<uint32_t> parent(verts.size());
		std::iota(parent.begin(), parent.end(), 0u);
		std::function<uint32_t(uint32_t)> findRoot = [&](uint32_t a) {
			while (parent[a] != a)
				a = parent[a] = parent[parent[a]];
			return a;
		};
		auto join = [&](uint32_t a, uint32_t b) { parent[findRoot(a)] = findRoot(b); };
		for (size_t i = 0; i + 2 < indices.size(); i += 3)
			join(indices[i], indices[i + 1]), join(indices[i], indices[i + 2]);
		std::unordered_map<uint64_t, uint32_t> spots;
		for (uint32_t i = 0; i < verts.size(); i++) {
			auto q = [](float a) { return static_cast<uint64_t>(static_cast<int64_t>(std::floor(a * 20.0f)) & 0x1FFFFF); };
			const uint64_t key = q(verts[i].x) | (q(verts[i].y) << 21) | (q(verts[i].z) << 42);
			if (auto [it, fresh] = spots.try_emplace(key, i); !fresh)
				join(i, it->second);
		}
		std::unordered_map<uint32_t, std::vector<uint32_t>> groups;
		for (uint32_t i = 0; i < verts.size(); i++)
			groups[findRoot(i)].push_back(i);
		for (auto& [root, members] : groups) {
			pieces++;
			if (members.size() < 12) {
				dropped.push_back(std::format("{}: a piece of {} vertices (too few)", name, members.size()));
				continue;
			}
			RE::NiPoint3 mean{};
			for (auto i : members)
				mean += verts[i];
			mean = mean / static_cast<float>(members.size());
			double cov[3][3]{};
			for (auto i : members) {
				const double d[3]{ verts[i].x - mean.x, verts[i].y - mean.y, verts[i].z - mean.z };
				for (int r = 0; r < 3; r++)
					for (int c = 0; c < 3; c++)
						cov[r][c] += d[r] * d[c];
			}
			double vec[3][3], val[3];
			Eigen3(cov, vec, val);
			RE::NiPoint3 axis{ static_cast<float>(vec[0][0]), static_cast<float>(vec[1][0]), static_cast<float>(vec[2][0]) };
			axis = axis / std::max(axis.Length(), 1e-6f);
			float lo = FLT_MAX, hi = -FLT_MAX, sum = 0.0f, sum2 = 0.0f;
			for (auto i : members) {
				const RE::NiPoint3 d = verts[i] - mean;
				const float along = d.Dot(axis);
				lo = std::min(lo, along), hi = std::max(hi, along);
				const float across = (d - axis * along).Length();
				sum += across, sum2 += across * across;
			}
			const float n = static_cast<float>(members.size());
			const float radius = sum / n;
			const float spread = std::sqrt(std::max(sum2 / n - radius * radius, 0.0f));
			const float length = hi - lo;
			const float error = spread / std::max(radius, 1e-3f);
			const float round = static_cast<float>(val[2] / std::max(val[1], 1e-9));  // 1 = round across, 0 = flat
			std::string why;
			if (radius < 1.0f)
				why = "too thin";
			else if (length < 3.0f * radius)
				why = std::format("not long (length {:.0f}, radius {:.1f})", length, radius);
			else if (round < 0.2f)
				why = std::format("flat ({:.2f})", round);
			else if (error > 0.35f)
				why = std::format("not a cylinder (error {:.2f})", error);
			if (!why.empty()) {
				dropped.push_back(std::format("{}: {}", name, why));
				continue;
			}
			FuelLog log;
			log.low = mean + axis * lo;
			log.high = mean + axis * hi;
			if (log.low.z > log.high.z)
				std::swap(log.low, log.high);
			log.radius = radius;
			log.error = error;
			fit.logs.push_back(log);
		}
		return RE::BSVisit::BSVisitControl::kContinue;
	});
	// the core: the middle of the points where two logs cross (closer than their radii), at the highest crossing; else above the logs' middle
	float best = -FLT_MAX;
	RE::NiPoint3 crossSum{};
	int crossings = 0;
	for (size_t i = 0; i < fit.logs.size(); i++) {
		for (size_t k = i + 1; k < fit.logs.size(); k++) {
			RE::NiPoint3 p, q;
			ClosestPoints(fit.logs[i].low, fit.logs[i].high, fit.logs[k].low, fit.logs[k].high, p, q);
			if (p.GetDistance(q) > 1.5f * (fit.logs[i].radius + fit.logs[k].radius))
				continue;
			const RE::NiPoint3 m = (p + q) * 0.5f;
			crossSum += m;
			crossings++;
			if (m.z > best)
				best = m.z, fit.crossed = true;
		}
	}
	if (fit.crossed) {  // the middle of every crossing (the pile's centre), at the highest crossing's height
		fit.apex = crossSum / static_cast<float>(crossings);
		fit.apex.z = best;
	}

	if (!fit.crossed && !fit.logs.empty()) {
		RE::NiPoint3 mid{};
		float top = -FLT_MAX;
		for (auto& l : fit.logs) {
			mid += (l.low + l.high) * 0.5f;
			top = std::max(top, std::max(l.low.z, l.high.z) + l.radius);
		}
		fit.apex = mid / static_cast<float>(fit.logs.size());
		fit.apex.z = top;
	}
	std::string logs;
	for (auto& l : fit.logs) {
		const RE::NiPoint3 d = l.high - l.low;
		const float tilt = std::asin(std::clamp(d.z / std::max(d.Length(), 1e-3f), -1.0f, 1.0f)) * 57.2958f;
		logs += std::format("{}[length {:.0f}, radius {:.1f}, tilt {:.0f} deg, error {:.2f}, raised end ({:.0f}, {:.0f}, {:.0f})]", logs.empty() ? "" : " ", d.Length(), l.radius, tilt, l.error, l.high.x, l.high.y, l.high.z);
	}
	fit.note = std::format("{} fuel shape(s), {} piece(s), {} log(s) {}; core ({:.0f}, {:.0f}, {:.0f}) {}", shapes, pieces, fit.logs.size(), logs, fit.apex.x, fit.apex.y, fit.apex.z, fit.crossed ? "where logs cross" : "above the logs (none cross)");
	logger::info("[VolumetricFire] fuel fit '{}': {}{}{}", a_key, fit.note, dropped.empty() ? "" : "; not logs: ", [&] {
		std::string s;
		for (size_t i = 0; i < dropped.size() && i < 12; i++)
			s += (i ? ", " : "") + dropped[i];
		if (dropped.size() > 12)
			s += std::format(" (+{} more)", dropped.size() - 12);
		return s;
	}());
	return fuelFits.emplace(a_key, std::move(fit)).first->second;
}

// "anchor": "fuel": the row's copies placed from the fitted logs as ONE fire: a body volume sized to the whole pile (its
// footprint around the core where the logs cross, at least the row's tallest volume, at most 1.6 x it), rising from where
// the logs rest; smaller licks on the logs INSIDE that body (never at the log ends), on the raised logs taller. The copies
// are marched together, merged by a smooth union ("blend") and share one point of the loop, so they burn together.
// False = no log fitted: the table row as written
bool VolumetricFire::FuelRow(const TableRow& a_row, RE::NiAVObject* a_root, const std::string& a_key, Tracked& a_fire, TableRow& a_out, std::string& a_note)
{
	const auto& names = a_row.fuelNames.empty() ? detection.fuelNames : a_row.fuelNames;
	std::string key = a_key;
	for (auto& n : names)
		key += "|" + n;
	const FuelFit& fit = FitFuel(key, a_root, names);
	a_fire.fuelMarks.clear();
	if (fit.logs.empty()) {
		a_note = "anchor fuel: no log fitted on this mesh, the table's volumes";
		return false;
	}
	// how wide a volume is for its height: a baked kind keeps its own proportions (its box width per flame-band height); the
	// translated look takes the width it is given
	float widthPerHeight = 1.0f;
	for (auto& k : kinds) {
		if (!k.translated && Lower(k.name) == Lower(a_row.kind)) {
			widthPerHeight = k.sizeUnits.x / std::max((k.flameTop - k.flameBase) * k.sizeUnits.z, 1.0f);
			break;
		}
	}
	float tallest = 0.0f;
	for (auto& tv : a_row.volumes)
		tallest = std::max(tallest, tv.size.z);
	float minZ = FLT_MAX, meanRadius = 0.0f, reach = 0.0f;
	for (auto& l : fit.logs) {
		minZ = std::min(minZ, l.low.z);
		meanRadius += l.radius / static_cast<float>(fit.logs.size());
		reach = std::max(reach, RE::NiPoint3{ l.high.x - fit.apex.x, l.high.y - fit.apex.y, 0.0f }.Length());
		reach = std::max(reach, RE::NiPoint3{ l.low.x - fit.apex.x, l.low.y - fit.apex.y, 0.0f }.Length());
	}
	// the body: as wide as 80 % of the pile's reach on both sides of the core (the log ends burn least)
	const float footprint = 1.6f * reach;
	float bodyH = footprint / widthPerHeight;
	bodyH = tallest > 0.0f ? std::clamp(bodyH, tallest, 1.6f * tallest) : std::clamp(bodyH, 16.0f, 160.0f);
	const float bodyW = bodyH * widthPerHeight;
	a_out = a_row;
	a_out.volumes.clear();
	TableVolume body;
	const float bottom = std::min(minZ + 0.5f * meanRadius, fit.apex.z);
	body.offset = { fit.apex.x, fit.apex.y, bottom };
	body.size = { bodyW, bodyW, bodyH };
	a_out.volumes.push_back(body);
	// the licks: on each log, the point furthest from the core whose lick still lies inside the body (90 %)
	const float lickBase = 0.55f * bodyH;
	std::vector<TableVolume> licks;
	for (auto& l : fit.logs) {
		const RE::NiPoint3 d = l.high - l.low;
		const float length = d.Length();
		const float rise = std::clamp(d.z / std::max(length, 1e-3f), 0.0f, 1.0f);
		const float h = std::min(lickBase * (0.85f + 0.3f * rise), 0.7f * bodyH);
		const float w = h * widthPerHeight;
		const float inside = std::max(0.0f, 0.9f * (0.5f * bodyW - 0.5f * w));
		float bestDist = -1.0f;
		RE::NiPoint3 best{};
		for (int s = 0; s <= 20; s++) {
			const RE::NiPoint3 p = l.low + d * (static_cast<float>(s) / 20.0f);
			const float dist = RE::NiPoint3{ p.x - fit.apex.x, p.y - fit.apex.y, 0.0f }.Length();
			if (dist <= inside && dist > bestDist)
				bestDist = dist, best = p;
		}
		if (bestDist < 0.15f * bodyW)
			continue;  // nothing of this log inside the body away from the core: the body covers it
		bool crowded = false;
		for (auto& o : licks)
			crowded = crowded || RE::NiPoint3{ o.offset.x - best.x, o.offset.y - best.y, 0.0f }.Length() < 0.5f * w;
		if (crowded)
			continue;
		TableVolume tv;
		tv.offset = { best.x, best.y, std::max(best.z, bottom) };
		tv.size = { w, w, h };
		licks.push_back(tv);
	}
	std::sort(licks.begin(), licks.end(), [](const TableVolume& a, const TableVolume& b) { return a.size.z > b.size.z; });
	for (auto& tv : licks) {
		if (a_out.volumes.size() >= static_cast<size_t>(std::min(detection.maxTiles, kMaxCopies)))
			break;
		a_out.volumes.push_back(tv);
	}
	for (auto& tv : a_out.volumes)
		tv.phase = 0.0f;  // one point of the loop for every copy: they flicker together
	a_fire.merged = true;
	a_fire.blend = a_row.blend;
	// the debug view: each log's axis as a dotted line and a larger mark at its raised end, the core larger still (world)
	const auto& xf = a_root->world;
	for (auto& l : fit.logs) {
		for (int k = 0; k <= 6; k++)
			a_fire.fuelMarks.emplace_back(xf * (l.low + (l.high - l.low) * (static_cast<float>(k) / 6.0f)), 1.5f * xf.scale);
		a_fire.fuelMarks.emplace_back(xf * l.high, 5.0f * xf.scale);
	}
	a_fire.fuelMarks.emplace_back(xf * fit.apex, 8.0f * xf.scale);
	a_note = std::format("anchor fuel: {} log(s) fitted, core at ({:.0f}, {:.0f}, {:.0f}) {}; one body {:.0f} wide x {:.0f} tall + {} lick(s) inside it, merged (blend {:.2f})", fit.logs.size(), fit.apex.x, fit.apex.y, fit.apex.z, fit.crossed ? "where logs cross" : "(no crossing)", bodyW, bodyH, a_out.volumes.size() - 1, a_row.blend);
	return true;
}

// the row's fire: "translated" (the default) = its own flame card(s), found on this 3D by their texture (the material holds
// the textures the volume samples); a layer whose card is not on this 3D (a patched mesh) is left out, the main one missing
// = the Default Fire. Returns the translated kind (UINT32_MAX: none installed), a_fire.lookLayers 0 = the Default Fire
uint32_t VolumetricFire::FindLook(Tracked& a_fire, const TableRow& a_row, RE::NiAVObject* a_root)
{
	a_fire.lookLayers = 0;
	a_fire.lookShape[0] = a_fire.lookShape[1] = nullptr;
	uint32_t translatedKind = UINT32_MAX;
	for (uint32_t k = 0; k < kinds.size() && translatedKind == UINT32_MAX; k++) {
		if (kinds[k].translated)
			translatedKind = k;
	}
	if (!settings.Translated || translatedKind == UINT32_MAX || a_row.lookLayers < 1 || a_row.defaultFire)
		return translatedKind;
	RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_geom) {
		auto prop = a_geom->GetGeometryRuntimeData().shaderProperty.get();
		auto effect = prop ? netimmerse_cast<RE::BSEffectShaderProperty*>(prop) : nullptr;
		auto material = effect ? static_cast<RE::BSEffectShaderMaterial*>(effect->GetMaterial()) : nullptr;
		if (!material || material->sourceTexturePath.empty())
			return RE::BSVisit::BSVisitControl::kContinue;
		const std::string source = Lower(material->sourceTexturePath.c_str());
		const std::string palette = Lower(material->greyscaleTexturePath.empty() ? "" : material->greyscaleTexturePath.c_str());
		// equal, or one path ends with the other at a folder boundary (fire.dds is textures\effects\fire.dds, not badfire.dds)
		auto tail = [](const std::string& a_long, const std::string& a_short) {
			return a_long.size() > a_short.size() && a_long.ends_with(a_short) && a_long[a_long.size() - a_short.size() - 1] == '\\';
		};
		auto same = [&](const std::string& a_have, const std::string& a_want) { return a_have == a_want || tail(a_have, a_want) || tail(a_want, a_have); };
		for (int i = 0; i < a_row.lookLayers; i++) {
			// the flame texture and (when the table names one) the palette: two shapes sharing a strip can differ in palette
			const auto& want = a_row.look[i];
			if (!a_fire.lookShape[i] && same(source, want.texture) && (want.palette.empty() || (!palette.empty() && same(palette, want.palette))))
				a_fire.lookShape[i] = a_geom;
		}
		return RE::BSVisit::BSVisitControl::kContinue;
	});
	if (a_fire.lookShape[0]) {
		a_fire.look[0] = a_row.look[0];
		a_fire.lookLayers = 1;
		if (a_row.lookLayers > 1 && a_fire.lookShape[1]) {
			a_fire.look[1] = a_row.look[1];
			a_fire.lookLayers = 2;
		} else
			a_fire.lookShape[1] = nullptr;
	} else {
		a_fire.lookShape[1] = nullptr;
		logger::info("[VolumetricFire] '{}': its table look's card ('{}') is not on this mesh: the Default Fire instead", a_root->name.c_str(), a_row.look[0].texture);
	}
	return translatedKind;
}

// a "measure" row (torches): its volume measured from its card with the Default Fire's kind (MeasureVolumes); a translated
// row turns each into the card's own flame - the kind's flame band is the flame's height, as wide as the card
void VolumetricFire::TranslateMeasured(Tracked& a_fire, const TableRow& a_row, RE::NiAVObject* a_root)
{
	const uint32_t translatedKind = FindLook(a_fire, a_row, a_root);
	if (a_fire.lookLayers < 1)
		return;
	for (auto& v : a_fire.volumes) {
		if (v.kind >= kinds.size() || kinds[v.kind].translated)
			continue;
		const auto& kind = kinds[v.kind];
		const float h = std::max((kind.flameTop - kind.flameBase) * v.size.z, 1.0f);
		const float w = h * a_fire.look[0].aspect;
		v.bottom.z += kind.flameBase * v.size.z;
		v.size = { w, w, h };
		v.kind = translatedKind;
	}
}

// a table row's volumes through the reference's own transform (its 3D root's world: placement, turn and scale)
void VolumetricFire::PlaceRow(Tracked& a_fire, const TableRow& a_row, RE::NiAVObject* a_root)
{
	const auto& xf = a_root->world;
	const float yaw = std::atan2(xf.rotate.entry[1][0], xf.rotate.entry[0][0]);
	const uint32_t translatedKind = FindLook(a_fire, a_row, a_root);
	if (a_fire.lookLayers > 0) {
		// the fire's own flame: the table's volumes as they are (the flames' bottom centre and height), as wide as the card at
		// that height (at least the table's width)
		for (auto& tv : a_row.volumes) {
			const RE::NiPoint3 at = xf * RE::NiPoint3{ tv.offset.x, tv.offset.y, tv.offset.z };
			const float h = tv.size.z * xf.scale;
			const float w = std::max(h * a_fire.look[0].aspect, tv.size.x * xf.scale);
			Tracked::Volume v;
			v.kind = translatedKind;
			v.size = { w, w, h };
			v.bottom = at;
			v.yaw = yaw + tv.yaw * 0.01745329f;
			v.phase = a_fire.phase + tv.phase;
			v.gain = tv.gain * a_row.gain;
			a_fire.volumes.push_back(v);
		}
		a_fire.torch = a_fire.tooSmall;
		return;
	}
	uint32_t kindIndex = UINT32_MAX;
	for (uint32_t k = 0; k < kinds.size() && kindIndex == UINT32_MAX; k++) {
		if (!kinds[k].translated && Lower(kinds[k].name) == Lower(a_row.kind))
			kindIndex = k;
	}
	for (uint32_t k = 0; k < kinds.size() && kindIndex == UINT32_MAX; k++) {
		if (!kinds[k].translated && kinds[k].isSmall == a_fire.tooSmall)
			kindIndex = k;
	}
	if (kindIndex == UINT32_MAX)
		return;
	const auto& kind = kinds[kindIndex];
	const float band = std::max((kind.flameTop - kind.flameBase) * kind.sizeUnits.z, 1.0f);
	for (auto& tv : a_row.volumes) {
		const RE::NiPoint3 at = xf * RE::NiPoint3{ tv.offset.x, tv.offset.y, tv.offset.z };
		const float s = tv.size.z * xf.scale / band;
		Tracked::Volume v;
		v.kind = kindIndex;
		v.size = { kind.sizeUnits.x * s, kind.sizeUnits.y * s, kind.sizeUnits.z * s };
		v.bottom = { at.x, at.y, at.z - kind.flameBase * v.size.z };
		v.yaw = yaw + tv.yaw * 0.01745329f;
		v.phase = a_fire.phase + tv.phase;
		v.gain = tv.gain * a_row.gain;
		a_fire.volumes.push_back(v);
	}
	a_fire.torch = kind.isSmall;
}

// a mesh with no table row: its volumes measured from its flame cards' bounds (and the burning bed under them), once
void VolumetricFire::MeasureVolumes(Tracked& a_fire, RE::FormID a_id, RE::TESObjectREFR* a_ref)
{
	if (a_fire.kind >= kinds.size())
		return;
	const auto fp = Measure(a_fire.cards, detection.tileRatio, detection.maxTiles);
	const RE::NiPoint3 center = (fp.lo + fp.hi) * 0.5f;
	const auto& kind = kinds[a_fire.kind];
	a_fire.torch = kind.isSmall;
	// the bed's centre and its highest shape's middle (spheres: the centre is the best height there is)
	struct
	{
		bool valid = false;
		RE::NiPoint3 center{};
		float top = 0.0f;
		float radius = 0.0f;  // the largest bed shape's bound: the flames are no wider than what burns
	} bed;
	{
		float w = 0.0f;
		for (auto& b : a_fire.bed) {
			const auto& wb = b->worldBound;
			if (wb.radius < 1.0f)
				continue;
			bed.center += wb.center * wb.radius;
			w += wb.radius;
			bed.top = bed.valid ? std::max(bed.top, wb.center.z) : wb.center.z;
			bed.radius = std::max(bed.radius, wb.radius);
			bed.valid = true;
		}
		if (w > 0.0f)
			bed.center = bed.center / w;
	}
	if (kind.isSmall) {
		// a torch: the flame's real height from its card (the card's bound is its diagonal, inflated), anchored at the
		// flame's foot, one volume
		float cardRadius = 0.0f;
		RE::NiPoint3 cardCenter{};
		for (auto& card : a_fire.cards) {
			if (card->worldBound.radius > cardRadius) {
				cardRadius = card->worldBound.radius;
				cardCenter = card->worldBound.center;
			}
		}
		const float flameHeight = std::max(cardRadius * detection.smallHeightPerRadius, 1.0f);
		const float scale = flameHeight / std::max(kind.refFlameHeight, 1.0f);
		Tracked::Volume v;
		v.kind = a_fire.kind;
		v.size = { kind.sizeUnits.x * scale, kind.sizeUnits.y * scale, kind.sizeUnits.z * scale };
		v.bottom = { cardCenter.x, cardCenter.y, cardCenter.z - kind.anchorDrop * flameHeight + kind.originUnits.z * scale };
		v.yaw = a_ref->GetAngleZ();
		v.phase = a_fire.phase;
		a_fire.volumes.push_back(v);
		return;
	}
	// a long footprint (a hearth, a pit) is cut into tiles along its length, each a fire of the footprint's width with its
	// own point of the loop, so neighbours do not flicker in sync
	float radius = std::max(0.5f * (fp.tiles > 1 || kind.line ? fp.width : fp.length), 1.0f);
	// big vanilla cards: no wider than the wood, and no wider than the largest flame card itself (a card's bound is its
	// half-diagonal, so its half-width is the bound over sqrt 2) - a flat coal base's bound can be wider than the fire
	float cardRadius = 0.0f;
	for (auto& card : a_fire.cards)
		cardRadius = std::max(cardRadius, card->worldBound.radius);
	if (bed.valid && !kind.line && fp.tiles == 1) {
		radius = std::min(radius, std::max(bed.radius, 8.0f));
		if (cardRadius > 1.0f)
			radius = std::min(radius, std::max(cardRadius * 0.7071f, 8.0f));
	}
	float scale = radius / std::max(kind.refFlameRadius, 1.0f) * kDefaultSize;
	int tiles = fp.tiles;
	float lineYaw = 0.0f;
	float length = fp.length;
	if (kind.line) {
		// a line kind: the burning area only - the cards' bound is inflated by their spheres, so it is narrowed (60 %) and
		// its ends inset (15 % each); pieces laid end to end along the length (the kind's Y along the long axis)
		length = 0.7f * fp.length;
		scale = std::max(0.6f * fp.width, 1.0f) / std::max(kind.refWidth, 1.0f) * kDefaultSize;
		tiles = std::clamp(static_cast<int>(std::round(length / std::max(kind.sizeUnits.y * scale * 0.85f, 1.0f))), 1, std::max(detection.maxTiles, 1));
		lineYaw = fp.alongX ? -1.5707963f : 0.0f;
	}
	// the visible flames no taller than the cards' own bound (a hearth's flames fill about half its box, a campfire's 45 %;
	// the bound is a sphere's, so a hearth takes 75 % of it)
	scale = std::min(scale, (kind.line ? 0.75f : 1.0f) * fp.height / std::max((kind.line ? 0.5f : kFlameShare) * kind.sizeUnits.z, 1.0f));
	const float step = length / static_cast<float>(tiles);  // tiles sit a footprint width apart; the jitter leaves gaps
	for (int t = 0; t < tiles; t++) {
		RE::NiPoint3 c = center;
		if (tiles > 1)
			(fp.alongX ? c.x : c.y) += (static_cast<float>(t) + 0.5f) * step - 0.5f * length;
		// each tile its own height (0.8 .. 1.05): a row of fires is not one even sheet
		const uint32_t h = (a_id * 2654435761u) ^ (static_cast<uint32_t>(t + 1) * 40503u);
		const float tileScale = scale * (0.8f + 0.25f * static_cast<float>(h % 1000u) / 1000.0f);
		Tracked::Volume v;
		v.kind = a_fire.kind;
		v.size = { kind.sizeUnits.x * tileScale, kind.sizeUnits.y * tileScale, kind.sizeUnits.z * tileScale };
		v.bottom = { c.x + kind.originUnits.x * tileScale, c.y + kind.originUnits.y * tileScale, c.z - kind.anchorDrop * radius + kind.originUnits.z * tileScale };
		if (bed.valid) {
			// vanilla meshes: big cards or particle emitters put the bound's centre high - the flames start in the wood
			if (a_fire.particleCards && tiles == 1) {
				v.bottom.x = bed.center.x + kind.originUnits.x * tileScale;
				v.bottom.y = bed.center.y + kind.originUnits.y * tileScale;
			}
			v.bottom.z = std::min(v.bottom.z, bed.top + kind.originUnits.z * tileScale);
		}
		v.yaw = kind.line ? lineYaw + (t % 2 ? 3.14159265f : 0.0f) : a_ref->GetAngleZ() + 1.7f * static_cast<float>(t);
		v.phase = a_fire.phase + 7.3f * static_cast<float>(t);
		v.gain = 0.85f + 0.25f * static_cast<float>((h / 1000u) % 1000u) / 1000.0f;
		// a line's two end pieces fade out toward their outer end; a piece turned round (odd t) has its outer end at the
		// other side of its box
		if (kind.line) {
			const bool first = t == 0, last = t == tiles - 1, flipped = (t % 2) != 0;
			v.fadeLo = (first && !flipped) || (last && flipped);
			v.fadeHi = (last && !flipped) || (first && flipped);
		}
		a_fire.volumes.push_back(v);
	}
}

// the flame cards of one reference's 3D: effect-shader geometry whose source or palette texture is a known flame texture,
// or (the scroller rule) a palette-mapped effect card driven by a float controller whose name says flame / fire. The
// mapping data comes off them: emissive gain, scroll speed, tint
bool VolumetricFire::FindCards(RE::NiAVObject* a_root, Tracked& a_fire, std::string& a_found)
{
	float gainSum = 0.0f, speedSum = 0.0f, gainOverride = 1.0f, speedOverride = 1.0f;
	int speedCount = 0;
	float3 tintSum{ 0.0f, 0.0f, 0.0f };
	a_fire.bed.clear();
	a_fire.extraFlames.clear();
	a_fire.particleCards = false;
	std::string effects;                     // every effect shape and what was decided for it (logged once per model)
	std::vector<std::string> geometryNames;  // every geometry's name: the mesh variant's signature
	// a flame card: kept, and its look (gain, speed, hue) read off its material
	auto addCard = [&](RE::BSGeometry* a_geom, RE::BSEffectShaderProperty* effect, RE::BSEffectShaderMaterial* material, const std::string& source, const std::string& palette, const char* how) {
		a_fire.cards.emplace_back(a_geom);
		if (netimmerse_cast<RE::NiParticleSystem*>(a_geom))
			a_fire.particleCards = true;
		const auto& c = material->baseColor;
		const float lum = 0.2126f * c.red + 0.7152f * c.green + 0.0722f * c.blue;
		gainSum += lum * material->baseColorScale;
		const float peak = std::max({ c.red, c.green, c.blue, 1e-3f });
		tintSum = { tintSum.x + c.red / peak, tintSum.y + c.green / peak, tintSum.z + c.blue / peak };
		for (auto ctrl = effect->GetControllers(); ctrl; ctrl = ctrl->GetNext()) {
			if (ctrl->frequency > 0.0f) {
				speedSum += ctrl->frequency;
				speedCount++;
			}
		}
		for (auto& [pattern, gs] : detection.overrides) {
			if (source.find(pattern) != std::string::npos || palette.find(pattern) != std::string::npos) {
				gainOverride = gs.x;
				speedOverride = gs.y;
			}
		}
		if (a_found.size() < 400)
			a_found += std::format("{}'{}' {} ({}){}", a_found.empty() ? "" : ", ", a_geom->name.c_str(), source.empty() ? palette : source, how, "");
	};
	// a heat-haze card drawn through the flame palette and named as a flame: the only flame of vanilla's
	// fxfirewithembers01_lite (the Dragonsreach throne braziers) - a card only when the mesh has no other
	struct HazeFlame
	{
		RE::BSGeometry* geom;
		RE::BSEffectShaderProperty* effect;
		RE::BSEffectShaderMaterial* material;
		std::string source, palette;
	};
	std::vector<HazeFlame> hazeFlames;
	RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_geom) {
		geometryNames.push_back(Lower(a_geom->name.c_str()));
		{
			// the bed: logs and coal shapes (any shader) - not flames, smoke, glow, heat haze or the stones
			const std::string n = Lower(a_geom->name.c_str());
			if (ContainsAny(n, { "coal", "log", "burningwood", "woodfire" }) && !ContainsAny(n, { "flame", "smoke", "glow", "warp", "rock", "stone" }))
				a_fire.bed.emplace_back(a_geom);
		}
		auto prop = a_geom->GetGeometryRuntimeData().shaderProperty.get();
		auto effect = prop ? netimmerse_cast<RE::BSEffectShaderProperty*>(prop) : nullptr;
		auto material = effect ? effect->GetMaterial() : nullptr;
		if (!material)
			return RE::BSVisit::BSVisitControl::kContinue;
		const std::string source = Lower(material->sourceTexturePath.empty() ? "" : material->sourceTexturePath.c_str());
		const std::string palette = Lower(material->greyscaleTexturePath.empty() ? "" : material->greyscaleTexturePath.c_str());
		std::string names = Lower(a_geom->name.c_str());
		if (a_geom->parent)
			names += "|" + Lower(a_geom->parent->name.c_str());
		const std::string own = Lower(a_geom->name.c_str());
		// a flame-named effect shape: hidden with the cards whatever its texture (fxfirewithemberslogs01's Flames02grant06)
		const bool flameNamed = ContainsAny(own, { "flame" }) && !ContainsAny(own, { "glow", "smoke", "warp", "coal", "ember" });
		auto note = [&](const char* a_what) {
			if (effects.size() < 1200)
				effects += std::format("{}'{}' src '{}' pal '{}' {}", effects.empty() ? "" : " | ", a_geom->name.c_str(), source, palette, a_what);
		};
		if (ContainsAny(source, detection.ignoreTextures) || ContainsAny(own, detection.ignoreNames)) {
			if (flameNamed) {
				a_fire.extraFlames.emplace_back(a_geom);
				note("ignored texture/name -> hidden with cards");
				if (ContainsAny(palette, detection.flameTextures) && !ContainsAny(own, detection.ignoreNames))
					hazeFlames.push_back({ a_geom, effect, material, source, palette });
			} else
				note("ignored");
			return RE::BSVisit::BSVisitControl::kContinue;
		}
		bool flame = ContainsAny(source, detection.flameTextures) || ContainsAny(palette, detection.flameTextures);
		const char* how = "texture";
		// the scroller rule: a flame strip is palette-mapped in colour AND alpha and driven by a controller (coal beds and glow
		// cards map colour only)
		if (!flame && detection.scrollerRule && effect->GetControllers() &&
			effect->flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kGrayscaleToPaletteColor, RE::BSShaderProperty::EShaderPropertyFlag::kGrayscaleToPaletteAlpha)) {
			flame = ContainsAny(names, detection.flameNames);
			how = "scroller";
		}
		if (flame && ContainsAny(source + "|" + palette, detection.smallPatterns))
			a_fire.tooSmall = true;
		if (!flame) {
			if (flameNamed) {
				a_fire.extraFlames.emplace_back(a_geom);
				note("not a card -> hidden with cards");
			} else
				note("left");
			return RE::BSVisit::BSVisitControl::kContinue;
		}
		note(how);

		addCard(a_geom, effect, material, source, palette, how);
		return RE::BSVisit::BSVisitControl::kContinue;
	});
	if (a_fire.cards.empty() && !hazeFlames.empty()) {
		for (auto& h : hazeFlames) {
			std::erase(a_fire.extraFlames, static_cast<RE::NiAVObject*>(h.geom));
			addCard(h.geom, h.effect, h.material, h.source, h.palette, "palette flame");
		}
	}
	std::sort(geometryNames.begin(), geometryNames.end());
	uint32_t hash = 2166136261u;
	for (size_t i = 0; i < geometryNames.size(); i++) {
		for (const char ch : (i ? "|" : "") + geometryNames[i])
			hash = (hash ^ static_cast<uint8_t>(ch)) * 16777619u;
	}
	a_fire.signature = hash;
	// only fires are logged (every loaded mesh passes through here)
	if (const std::string model = a_root ? a_root->name.c_str() : ""; !a_fire.cards.empty() && effectsLogged.insert(model).second)
		logger::info("[VolumetricFire] effect shapes of '{}': {} card(s), {} other flame shape(s) hidden with them; {}", model, a_fire.cards.size(), a_fire.extraFlames.size(), effects);
	const float n = static_cast<float>(std::max<size_t>(a_fire.cards.size(), 1));
	a_fire.gain = std::clamp(std::sqrt(std::max(gainSum / n, 0.0f)), 0.5f, 2.0f) * gainOverride;
	a_fire.speed = (speedCount ? std::clamp(speedSum / speedCount, 0.5f, 2.0f) : 1.0f) * speedOverride;
	a_fire.tint = { tintSum.x / n, tintSum.y / n, tintSum.z / n };
	return !a_fire.cards.empty();
}

bool VolumetricFire::Alive(const Tracked& a_fire)
{
	if (!a_fire.root)
		return false;
	auto ref = a_fire.ref.get();
	return ref && !Gone(ref.get()) && ref->Get3D() == a_fire.root;
}

// in the scene the player is in: its cell attached, and inside the player's own cell when indoors (an interior just left
// stays loaded for a while - its fires held the nearest-fire slots and the new room's fires came in as mesh flames)
bool VolumetricFire::InScene(const Tracked& a_fire)
{
	auto ref = a_fire.ref.get();
	auto player = RE::PlayerCharacter::GetSingleton();
	auto cell = ref ? ref->GetParentCell() : nullptr;
	auto here = player ? player->GetParentCell() : nullptr;
	if (!cell || !cell->IsAttached())
		return false;
	if (!here)
		return true;
	return here->IsInteriorCell() ? cell == here : !cell->IsInteriorCell();
}

// the fire's shapes are still the geometry of its live 3D: found again by walking down from the root (valid while Alive) and
// compared as addresses, never dereferenced first - a 3D unloaded and another allocated at the same address (the game's
// pools reuse blocks) passes Alive(), but not this
bool VolumetricFire::ShapesValid(const Tracked& a_fire)
{
	if (!Alive(a_fire))
		return false;
	std::vector<const RE::NiAVObject*> live;
	RE::BSVisit::TraverseScenegraphGeometries(a_fire.root, [&](RE::BSGeometry* a_geom) {
		live.push_back(a_geom);
		return RE::BSVisit::BSVisitControl::kContinue;
	});
	std::sort(live.begin(), live.end());
	auto has = [&](const RE::NiAVObject* a_shape) { return !a_shape || std::binary_search(live.begin(), live.end(), a_shape); };
	return std::all_of(a_fire.cards.begin(), a_fire.cards.end(), has) && std::all_of(a_fire.extraFlames.begin(), a_fire.extraFlames.end(), has) &&
	       std::all_of(a_fire.bed.begin(), a_fire.bed.end(), has) && has(a_fire.lookShape[0]) && has(a_fire.lookShape[1]);
}

void VolumetricFire::SetCardsHidden(Tracked& a_fire, bool a_hidden)
{
	if (a_fire.hidden == a_hidden)
		return;
	if (!Alive(a_fire)) {
		// its 3D is gone (cell unloaded) or replaced: the old cards may already be freed - never touch them
		a_fire.hidden = false;
		a_fire.culledByUs.clear();
		return;
	}
	// only shapes still in the live 3D are touched (a hide or show is rare: the walk is cheap here)
	std::vector<RE::NiAVObject*> live;
	RE::BSVisit::TraverseScenegraphGeometries(a_fire.root, [&](RE::BSGeometry* a_geom) {
		live.push_back(a_geom);
		return RE::BSVisit::BSVisitControl::kContinue;
	});
	std::sort(live.begin(), live.end());
	if (!a_hidden) {
		// shown again: only what the hide culled (a shape something else had culled stays culled)
		for (auto* shape : a_fire.culledByUs) {
			if (std::binary_search(live.begin(), live.end(), shape))
				shape->SetAppCulled(false);
		}
		a_fire.culledByUs.clear();
		a_fire.hidden = false;
		return;
	}
	a_fire.culledByUs.clear();
	auto cull = [&](RE::NiAVObject* a_shape) {
		if (a_shape && std::binary_search(live.begin(), live.end(), a_shape) && !a_shape->GetAppCulled() &&
			std::find(a_fire.culledByUs.begin(), a_fire.culledByUs.end(), a_shape) == a_fire.culledByUs.end()) {
			a_shape->SetAppCulled(true);
			a_fire.culledByUs.push_back(a_shape);
		}
	};
	for (auto& card : a_fire.cards)
		cull(card);
	for (auto& extra : a_fire.extraFlames)
		cull(extra);
	// the translated look's second card (a heat-haze card, otherwise left alone) is part of the volume: hidden with the cards
	if (auto second = a_fire.lookLayers > 1 ? a_fire.lookShape[1] : nullptr; second &&
																			 std::find(a_fire.cards.begin(), a_fire.cards.end(), second) == a_fire.cards.end() &&
																			 std::find(a_fire.extraFlames.begin(), a_fire.extraFlames.end(), second) == a_fire.extraFlames.end())
		cull(second);
	a_fire.hidden = a_hidden;
}

void VolumetricFire::UnhideAll()
{
	for (auto& [id, fire] : tracked)
		SetCardsHidden(fire, false);
}

void VolumetricFire::GameReset()
{
	UnhideAll();
	tracked.clear();
	logged.clear();
	selectState.clear();
	coverLogged.clear();
	pairLogged.clear();
	closeLogged.clear();
	scanCountdown = 0;
	work.clear();
	retry.clear();
	noRootTries.clear();
	queuedAt.clear();
	checkSkip.clear();
	lastCell = nullptr;
	needSweep = true;
}

// a reference whose 3D loaded or unloaded: checked on the render thread, a slice per frame
RE::BSEventNotifyControl VolumetricFire::LoadSink::ProcessEvent(const RE::TESObjectLoadedEvent* a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*)
{
	if (a_event && owner)
		owner->Queue(a_event->formID, Source::kEvent);
	return RE::BSEventNotifyControl::kContinue;
}

// a reference queued for a look on the render thread (from the event or the 3D attach, any thread)
void VolumetricFire::Queue(RE::FormID a_id, Source a_source)
{
	if (!listening)
		return;
	std::lock_guard lock(incomingLock);
	incoming.push_back({ a_id, a_source, std::chrono::steady_clock::now() });
}

// the game sets a reference's 3D here when its model is attached - for a placed or enabled reference too, whose model loads
// in the background (its object-loaded event came before the 3D or not at all, and it waited for the idle sweep). Actors
// have their own vtables and are not seen
void VolumetricFire::Set3DHook::thunk(RE::TESObjectREFR* a_ref, RE::NiAVObject* a_object, bool a_queue3DTasks)
{
	func(a_ref, a_object, a_queue3DTasks);
	if (a_ref && a_object)
		globals::features::volumetricFire.Queue(a_ref->GetFormID(), Source::kAttach);
}

RE::NiAVObject* VolumetricFire::Load3DHook::thunk(RE::TESObjectREFR* a_ref, bool a_backgroundLoading)
{
	auto result = func(a_ref, a_backgroundLoading);
	if (a_ref)
		globals::features::volumetricFire.Queue(a_ref->GetFormID(), Source::kLoad);
	return result;
}

void VolumetricFire::PostPostLoad()
{
	if (REL::Module::IsVR())
		return;
	stl::write_vfunc<0x6A, Load3DHook>(RE::VTABLE_TESObjectREFR[0]);
	stl::write_vfunc<0x6C, Set3DHook>(RE::VTABLE_TESObjectREFR[0]);
	logger::info("[VolumetricFire] Installed the 3D load and attach hooks");
}

const char* VolumetricFire::SourceName(Source a_source)
{
	switch (a_source) {
	case Source::kAttach:
		return "3D attached";
	case Source::kLoad:
		return "3D load";
	case Source::kCheck:
		return "fire check";
	default:
		return "load event";
	}
}

// once per fire that starts drawing (capped): what queued it and how long before - a new fire is timed from its attach
void VolumetricFire::LogPickup(RE::FormID a_id)
{
	auto it = queuedAt.find(a_id);
	if (pickupLines < kPickupLineCap) {
		pickupLines++;
		if (it == queuedAt.end())
			logger::info("[VolumetricFire] fire {:08X} picked up by the sweep", a_id);
		else if (it->second.source == Source::kCheck)
			logger::info("[VolumetricFire] fire {:08X} picked up by the fire check", a_id);
		else
			logger::info("[VolumetricFire] fire {:08X} picked up {:.0f} ms ({} frame(s)) after its {}", a_id,
				std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - it->second.at).count(), frameIndex - it->second.frame,
				SourceName(it->second.source));
		if (pickupLines == kPickupLineCap)
			logger::info("[VolumetricFire] pickup log: {} lines, the cap - no further pickup is logged until the game restarts", kPickupLineCap);
	}
	if (it != queuedAt.end())
		queuedAt.erase(it);
}

void VolumetricFire::DataLoaded()
{
	if (REL::Module::IsVR())
		return;
	loadSink.owner = this;
	if (auto events = RE::ScriptEventSourceHolder::GetSingleton())
		events->AddEventSink<RE::TESObjectLoadedEvent>(&loadSink);
	// the plugins are loaded: references and base objects in the rows become load-order FormIDs
	std::lock_guard tableGuard(tableLock);
	dataLoaded = true;
	ResolveKeys();
}

// every loaded reference queued once (after a load, or when the feature is switched on): later changes come from the event
void VolumetricFire::Sweep()
{
	auto tes = RE::TES::GetSingleton();
	auto player = RE::PlayerCharacter::GetSingleton();
	if (!tes || !player || !player->GetParentCell())
		return;
	work.clear();
	tes->ForEachReference([&](RE::TESObjectREFR* a_ref) {
		if (!Gone(a_ref))
			work.push_back(a_ref->GetFormID());
		return RE::BSContainer::ForEachResult::kContinue;
	});
	needSweep = false;
}

// one reference: tracked as a fire when its 3D carries flame cards (found from the cards themselves - no mesh list - each
// base form checked once; new fires logged once), dropped with its cards shown again when its 3D is gone. False = not done
// (a new base form over this frame's budget): it stays at the front of the queue
bool VolumetricFire::Classify(RE::FormID a_id, int& a_newBases)
{
	auto existing = tracked.find(a_id);
	// not ready yet (no 3D, no cell, still disabled, no cards in its 3D yet): looked at again every few frames for a few
	// seconds, never dropped to wait for the sweep. The tries start again whenever an event or a hook queues it
	auto notReady = [&](const char* /*a_why: why it is looked at again*/) {
		auto& tries = noRootTries[a_id];
		if (tries < kNoRootTries) {
			tries++;
			retry.emplace_back(a_id, frameIndex + kNoRootInterval);
		} else {
			noRootTries.erase(a_id);
			queuedAt.erase(a_id);
			SkipCheck(a_id);
		}
		return true;
	};
	auto drop = [&]() {
		queuedAt.erase(a_id);
		noRootTries.erase(a_id);
		SkipCheck(a_id);
		if (existing != tracked.end()) {
			SetCardsHidden(existing->second, false);
			tracked.erase(existing);
			coverDirty = true;
		}
		return true;
	};
	auto a_ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_id);
	if (!a_ref || a_ref->Is(RE::FormType::ActorCharacter)) {
		return drop();
	}
	auto base = a_ref->GetBaseObject();
	const auto knownBase = base ? baseHasFlames.find(base->GetFormID()) : baseHasFlames.end();
	const bool fireBase = knownBase != baseHasFlames.end() && knownBase->second;
	// queued by an event or a hook (not the sweep): it is on its way in
	const bool queued = queuedAt.contains(a_id);
	if (Gone(a_ref)) {
		// a fire enabled again: its 3D can come before the disabled flag is cleared - its cards shown now, looked at again
		const bool disabledOnly = !a_ref->IsDeleted() && !a_ref->IsMarkedForDeletion();
		if (disabledOnly && queued && fireBase) {
			if (existing != tracked.end()) {
				SetCardsHidden(existing->second, false);
				tracked.erase(existing);
				coverDirty = true;
			}
			return notReady("disabled: looked at again");
		}
		return drop();
	}
	auto root = a_ref->Get3D();
	auto cell = a_ref->GetParentCell();
	if (base && !root && existing == tracked.end() && (!cell || cell->IsAttached())) {
		// its load event or hook came before its 3D was attached (seen on AE 1.6.1170; a placed or enabled reference's model
		// loads in the background), or before it was put in a cell
		return notReady(cell ? "no 3D yet: looked at again" : "no cell yet: looked at again");
	}
	if (!base || !root) {
		return drop();
	}
	if (knownBase != baseHasFlames.end() && !knownBase->second) {
		return drop();
	}
	auto known = knownBase;
	if (known == baseHasFlames.end()) {
		if (a_newBases >= 4)  // a first look at a base walks its 3D: a few per frame
			return false;
		a_newBases++;
		auto model = base->As<RE::TESModel>();
		const std::string path = model && model->GetModel() ? Lower(model->GetModel()) : std::string{};
		if (path.empty() || ContainsAny(path, detection.ignore)) {
			baseHasFlames[base->GetFormID()] = false;
			return drop();
		}
		Tracked probe;
		std::string found;
		const bool hasCards = FindCards(root, probe, found);
		// no geometry under the root at all (the signature of no names): its 3D is not built yet - nothing is decided for
		// the base, which a first look would otherwise mark as no fire for the session
		if (!hasCards && probe.signature == 2166136261u)
			return notReady("no geometry in its 3D yet: looked at again");
		baseHasFlames[base->GetFormID()] = hasCards;
		if (probe.cards.empty()) {
			return drop();
		}
	}

	const bool isNew = existing == tracked.end();
	auto& fire = tracked[a_id];
	// the same 3D (and its shapes still in it): nothing to do; a load event or a failed shape check found it again
	if (fire.root == root && !fire.stale && fire.base == base->GetFormID()) {
		queuedAt.erase(a_id);
		noRootTries.erase(a_id);
		return true;
	}
	fire.stale = false;
	SetCardsHidden(fire, false);
	fire.cards.clear();
	fire.extraFlames.clear();
	fire.lookLayers = 0;
	fire.lookShape[0] = fire.lookShape[1] = nullptr;
	fire.tooSmall = false;
	fire.ref = a_ref->GetHandle();
	fire.base = base->GetFormID();
	fire.root = root;
	fire.kind = 0;
	fire.phase = static_cast<float>((a_id * 2654435761u) % 10007u) / 10007.0f * 60.0f;
	std::string found;
	FindCards(root, fire, found);
	const auto fp = Measure(fire.cards, detection.tileRatio, detection.maxTiles);
	if (fire.cards.empty()) {
		tracked.erase(a_id);
		coverDirty = true;  // it may have covered another fire: that one is looked at again now, not when this one is
		// a base known to burn whose 3D shows no cards yet: its 3D is not built yet
		if (fireBase && queued)
			return notReady("no flame cards in its 3D yet: looked at again");
		queuedAt.erase(a_id);
		noRootTries.erase(a_id);
		checkSkip[a_id] = root;
		return true;
	}
	if (fp.hi.z - fp.lo.z < 2.0f || fp.hi.x - fp.lo.x < 2.0f) {
		// the 3D is attached but not placed yet (bounds still empty): sizing it now would mis-classify it - try again
		tracked.erase(a_id);
		coverDirty = true;
		retry.emplace_back(a_id, frameIndex + kNoRootInterval);
		return true;
	}
	auto modelForm = base->As<RE::TESModel>();
	const std::string modelPath = modelForm && modelForm->GetModel() ? Lower(modelForm->GetModel()) : std::string{};
	fire.tooSmall = fire.tooSmall || fp.height < detection.minFlameHeight || ContainsAny(modelPath, detection.smallPatterns);
	// a hearth (by model, or a footprint long against its height) burns the line kind when one is installed; the others the
	// first round kind
	// (by footprint only when it is also long against its width: a near-square vanilla fire - fxfirewithembers02 in the
	// Dragonsreach pit, 173 x 132 x 80 - is a campfire whose spheres are low, not a line, and a line is not capped to its wood)
	const bool hearth = !fire.tooSmall && (ContainsAny(modelPath, detection.hearthPatterns) ||
											  (fp.length > detection.hearthRatio * fp.height && fp.length > 1.5f * fp.width));
	fire.kind = 0;
	bool kindFound = false;
	for (uint32_t k = 0; k < kinds.size(); k++) {
		if (!kinds[k].translated && kinds[k].isSmall == fire.tooSmall && (kinds[k].isSmall || kinds[k].line == hearth)) {
			fire.kind = k;
			kindFound = true;
			break;
		}
	}
	// no kind of its own sort: a large fire takes any baked large kind; none (or a torch) keeps its cards unless its table row
	// has a translated look (the translated kind has no frames to measure a fire with)
	for (uint32_t k = 0; !kindFound && !fire.tooSmall && k < kinds.size(); k++) {
		if (!kinds[k].translated && !kinds[k].isSmall) {
			fire.kind = k;
			kindFound = true;
		}
	}
	if (!kindFound)
		fire.kind = UINT32_MAX;
	// where it burns: its table row through its own transform, else measured from its cards - either way once, here
	fire.volumes.clear();
	fire.suppressed = false;
	fire.merged = false;
	// the row from what the game has now: this reference's current base (Base Object Swapper, record patches) and its model
	std::string from, anchorNote;
	std::optional<TableRow> found_row;
	{
		std::lock_guard tableGuard(tableLock);
		found_row = FindRow(a_ref, modelPath, fire.signature, from);
	}
	if (found_row && found_row->anchorFuel && !found_row->suppress) {
		TableRow onFuel;
		if (FuelRow(*found_row, root, std::format("{}|{:08x}", modelPath, fire.signature), fire, onFuel, anchorNote))
			found_row = std::move(onFuel), found_row->measure = false;
	}
	const TableRow* row = found_row ? &*found_row : nullptr;
	if (row && !row->measure) {
		fire.suppressed = row->suppress;
		if (!row->suppress)
			PlaceRow(fire, *row, root);
	} else if (row) {
		// a "measure" row (torches): placed from its own card as before, drawn with the row's fire - the kind it names (the
		// Default Fire's torch-sized copy) or its own flame translated
		for (uint32_t k = 0; k < kinds.size(); k++) {
			if (!kinds[k].translated && Lower(kinds[k].name) == Lower(row->kind) && kinds[k].isSmall == fire.tooSmall)
				fire.kind = k;
		}
		MeasureVolumes(fire, a_id, a_ref);
		TranslateMeasured(fire, *row, root);
		for (auto& v : fire.volumes)
			v.gain *= row->gain;
		fire.suppressed = row->suppress;
		if (row->suppress)
			fire.volumes.clear();

	} else {
		MeasureVolumes(fire, a_id, a_ref);
		if (untabled.insert(std::format("{}|{:08x}", modelPath, fire.signature)).second)
			logger::info("[VolumetricFire] no FireMeshes.json row for '{}' (signature {:08x}): measured from its flame cards", modelPath, fire.signature);
	}
	coverDirty = true;
	fire.centre = (fp.lo + fp.hi) * 0.5f;
	if (!fire.volumes.empty()) {
		fire.centre = {};
		for (auto& v : fire.volumes)
			fire.centre += RE::NiPoint3{ v.bottom.x, v.bottom.y, v.bottom.z + 0.5f * v.size.z };
		fire.centre = fire.centre / static_cast<float>(fire.volumes.size());
	}
	if (logged.insert(a_id).second) {
		const auto* first = fire.volumes.empty() || fire.volumes.front().kind >= kinds.size() ? nullptr : &fire.volumes.front();
		logger::info("[VolumetricFire] fire {:08X} base {:08X} '{}' model '{}' signature {:08x}: {} card(s) [{}]; bounds {:.0f} x {:.0f} x {:.0f} at ({:.0f}, {:.0f}, {:.0f}); gain {:.2f}; speed {:.2f}; other flame shapes hidden with them {}; {}; {} volume(s){}",
			a_id, base->GetFormID(), base->GetName(), modelPath, fire.signature, fire.cards.size(), found,
			fp.hi.x - fp.lo.x, fp.hi.y - fp.lo.y, fp.height, (fp.lo.x + fp.hi.x) * 0.5f, (fp.lo.y + fp.hi.y) * 0.5f, fp.lo.z, fire.gain, fire.speed, fire.extraFlames.size(),
			row ? (row->suppress ? "table: suppressed (another reference draws it)" : (row->measure ? "measured (table: measure)" : "from the table")) : "measured", fire.volumes.size(),
			first ? std::format(", first {} {:.0f} x {:.0f} x {:.0f} at ({:.0f}, {:.0f}, {:.0f}) yaw {:.2f}", kinds[first->kind].name, first->size.x, first->size.y, first->size.z, first->bottom.x, first->bottom.y, first->bottom.z, first->yaw) : std::string{});
		// which pack's row won (and which it beat, which patches changed it), and a fuel anchor's result
		if (!from.empty() || !anchorNote.empty())
			logger::info("[VolumetricFire] fire {:08X}: row from {}{}{}", a_id, from.empty() ? "patches only" : from, anchorNote.empty() ? "" : "; ", anchorNote);
	}
	noRootTries.erase(a_id);
	checkSkip.erase(a_id);
	if (isNew)
		LogPickup(a_id);
	else
		queuedAt.erase(a_id);
	return true;
}

// the tracked fires whose 3D is gone or replaced without an event, and the deferred ones whose time has come, back in the queue
void VolumetricFire::CheckTracked()
{
	for (auto it = tracked.begin(); it != tracked.end();) {
		if (!Alive(it->second)) {
			SetCardsHidden(it->second, false);
			work.push_back(it->first);
			it = tracked.erase(it);
			coverDirty = true;
		} else {
			// the 3D is the same address: its shapes must be too (else a new 3D at the old address - found again)
			if (!it->second.stale && !ShapesValid(it->second)) {
				it->second.stale = true;
				// a shape it hid that is still in the 3D is shown again (a removed one is never touched)
				SetCardsHidden(it->second, false);
				work.push_back(it->first);
			}
			++it;
		}
	}
}

// the deferred references whose time has come: at the FRONT of the queue (a sweep's thousands of references are behind
// them), checked every frame
void VolumetricFire::RetryDue()
{
	std::erase_if(retry, [&](const auto& a_entry) {
		if (static_cast<int32_t>(frameIndex - a_entry.second) < 0)
			return false;
		work.push_front(a_entry.first);
		return true;
	});
}

// a reference of a base known to burn, looked at with its current 3D and not drawn: the fire check leaves it until its 3D changes
void VolumetricFire::SkipCheck(RE::FormID a_id)
{
	auto ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_id);
	auto root = ref ? ref->Get3D() : nullptr;
	auto base = ref ? ref->GetBaseObject() : nullptr;
	if (!root || !base || Gone(ref))  // a disabled fire is not skipped: enabled again, it may get the same 3D address
		return;
	if (auto known = baseHasFlames.find(base->GetFormID()); known != baseHasFlames.end() && known->second)
		checkSkip[a_id] = root;
}

void VolumetricFire::FireCheck()
{
	auto tes = RE::TES::GetSingleton();
	if (!tes)
		return;
	const auto start = std::chrono::steady_clock::now();
	// the check's own cost is the time this thread ran in it: on a heavy list the thread is at times off the CPU for ~200 us
	// inside the window (round 9e), which wall time would count as ours
	ULONG64 cyclesStart = 0;
	QueryThreadCycleTime(GetCurrentThread(), &cyclesStart);
	const auto tscStart = __rdtsc();
	// the wall time before the first reference: the cell's reference lock is taken there, and a contended one puts this
	// thread to sleep (BSSpinLock: Sleep(0), then Sleep(1)) - a cost the check asks for, which running time would not show
	double firstWaitUs = -1.0;
	auto consider = [&](RE::TESObjectREFR* a_ref) {
		auto base = a_ref ? a_ref->GetBaseObject() : nullptr;
		if (!base)
			return;
		auto known = baseHasFlames.find(base->GetFormID());
		if (known == baseHasFlames.end() || !known->second)
			return;
		const auto id = a_ref->GetFormID();
		auto root = a_ref->Get3D();
		if (!root || Gone(a_ref) || tracked.contains(id) || queuedAt.contains(id))
			return;
		if (auto skip = checkSkip.find(id); skip != checkSkip.end() && skip->second == root)
			return;
		queuedAt.try_emplace(id, Queued{ Source::kCheck, std::chrono::steady_clock::now(), frameIndex });
		work.push_front(id);
	};
	// one cell's references from fireCheckRef on, until the frame's share (a reference count and a time budget) is used up:
	// fireCheckRef is left where the next frame goes on (0 once the cell is done). Returns whether the cell was finished.
	// The cell's reference IDs are copied once when a pass over it starts (one traversal under its lock, an ID per
	// reference); the frames after go on through that copy, outside the lock, never passing over a prefix again
	uint32_t looked = 0;
	auto walk = [&](RE::TESObjectCELL* a_cell) {
		if (a_cell != fireCheckCell || fireCheckRef == 0) {
			if (looked >= kFireCheckRefsPerFrame)  // the frame's share is used: the copy is taken next frame
				return false;
			fireCheckCell = a_cell;
			fireCheckRef = 0;
			fireCheckIds.clear();
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (firstWaitUs < 0.0)
					firstWaitUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
				if (a_ref)
					fireCheckIds.push_back(a_ref->GetFormID());
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}
		// the time is read every 4 references looked at, so every frame looks at 4 or more
		while (fireCheckRef < fireCheckIds.size()) {
			if (looked >= kFireCheckRefsPerFrame ||
				(looked > 0 && (looked & 3u) == 0 && std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() > kFireCheckBudgetUs))
				return false;
			looked++;
			if (auto ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(fireCheckIds[fireCheckRef++]); ref && ref->GetParentCell() == a_cell)
				consider(ref);
		}
		fireCheckRef = 0;
		return true;
	};
	if (auto interior = tes->interiorCell) {
		walk(interior);
	} else if (const auto length = tes->gridCells ? tes->gridCells->length : 0; length > 0) {
		// up to two of the loaded grid's cells a frame; a cell the frame's share ran out in is gone on with next frame
		const uint32_t count = length * length;
		for (int i = 0; i < 2; i++) {
			const uint32_t slot = fireCheckCursor % count;
			if (auto cell = tes->gridCells->GetCell(slot / length, slot % length); cell && cell->IsAttached() && !walk(cell))
				break;
			fireCheckCursor++;
		}
	}
	ULONG64 cyclesEnd = 0;
	QueryThreadCycleTime(GetCurrentThread(), &cyclesEnd);
	const auto tscSpan = __rdtsc() - tscStart;
	const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
	const double runningUs = tscSpan ? us * (std::min)(1.0, static_cast<double>(cyclesEnd - cyclesStart) / static_cast<double>(tscSpan)) : us;
	const double waitUs = (std::max)(firstWaitUs, 0.0);
	if (runningUs > fireCheckMaxUs * 1.25 && runningUs > 50.0 && fireCheckLines < 10) {
		fireCheckMaxUs = runningUs;
		fireCheckLines++;
		logger::info("[VolumetricFire] fire check: {:.0f} us running in one frame (the longest so far; {:.0f} us on the clock, {:.0f} us before the first reference)", runningUs, us, waitUs);
	}
	// a long wait for the cell's lock, or a frame far past anything seen, is logged whenever it happens (not only as a new longest)
	if ((waitUs > 200.0 || us > 500.0) && fireCheckFlagLines < 10) {
		fireCheckFlagLines++;
		logger::info("[VolumetricFire] fire check flag: {:.0f} us on the clock, {:.0f} us running, {:.0f} us before the first reference ({})",
			us, runningUs, waitUs, tes->interiorCell ? "interior" : "exterior");
	}
}

// the queue worked off within a time budget per frame
void VolumetricFire::ScanFires()
{
	{
		std::lock_guard lock(incomingLock);
		// a load event for a fire already tracked: its 3D may be a new one at the old address - found again when its shapes
		// are not in it (what it hid that is still there is shown again)
		for (const auto& in : incoming) {
			if (auto it = tracked.find(in.id); it != tracked.end() && !it->second.stale && !ShapesValid(it->second)) {
				it->second.stale = true;
				SetCardsHidden(it->second, false);  // only shapes still in its 3D are shown again
			}
			// the first queueing is the one timed (an attach and an event for the same reference: the earlier). Entries
			// left by references a cell change swept past are let go in bulk
			if (queuedAt.size() >= 16384)
				queuedAt.clear();
			queuedAt.try_emplace(in.id, Queued{ in.source, in.at, frameIndex });
			noRootTries.erase(in.id);  // queued again: its not-ready looks start again
		}
		// a fire just loaded, enabled or placed goes first: behind a sweep's queue (every reference of the loaded cells,
		// worked off at kScanBudget a frame) it waited seconds, showing its mesh flames. A 3D just attached is looked at
		// the next frame, after the game has placed it in the world (its bounds are empty until then)
		for (auto it = incoming.rbegin(); it != incoming.rend(); ++it) {
			if (it->source == Source::kAttach)
				retry.emplace_back(it->id, frameIndex + 1);
			else
				work.push_front(it->id);
		}
		incoming.clear();
	}

	if (auto player = RE::PlayerCharacter::GetSingleton()) {
		auto cell = player->GetParentCell();
		const bool wasInterior = lastCell && lastCell->IsInteriorCell();
		if (cell && cell != lastCell && (cell->IsInteriorCell() || wasInterior || !lastCell)) {
			needSweep = true;  // a door or a coc: every loaded reference looked at once more (cheap - bases are cached)
			cellChanged = true;
			// the cell just left: its fires leave the candidates now (their cards shown again), not when their 3D unloads
			for (auto it = tracked.begin(); it != tracked.end();) {
				if (!Alive(it->second) || !InScene(it->second)) {
					SetCardsHidden(it->second, false);
					selectState.erase(it->first);
					it = tracked.erase(it);
					coverDirty = true;
				} else
					++it;
			}
		}
		if (cell)
			lastCell = cell;
	}
	// another plugin sent rows: the table merged again and every fire classified again (once, not per frame)
	if (apiDirty.exchange(false)) {
		LoadTable();
		fuelFits.clear();
		UnhideAll();
		tracked.clear();
		selectState.clear();
		logged.clear();
		needSweep = true;
	}
	if (work.empty() && ++idleSweepFrames > 600)
		// about every 5-10 s while nothing is queued; bases are cached, so cheap
		needSweep = true;
	if (needSweep) {
		Sweep();
		idleSweepFrames = 0;
	}
	RetryDue();
	FireCheck();
	if (scanCountdown == 0) {
		CheckTracked();
		scanCountdown = kScanInterval;
	}
	scanCountdown--;
	// a sweep or the tracked check can change the set with nothing queued: the cover is settled here too (it was only
	// settled after a queued reference was classified, so a fire whose 3D came back by the check kept stale cover)
	if (coverDirty && work.empty())
		ResolveCover();
	if (work.empty())
		return;

	const auto start = std::chrono::steady_clock::now();
	int newBases = 0;
	int done = 0;
	// the frame after a door or a coc: the whole queue at once, so the new cell's fires are chosen before its first frame
	// draws (a fire placed a frame later came in as mesh flames and switched while walking in)
	const bool all = cellChanged;
	cellChanged = false;
	while (!work.empty()) {
		if (all)
			newBases = 0;
		if (!Classify(work.front(), newBases))
			break;
		work.pop_front();
		if (!all && (++done & 7) == 0 && std::chrono::steady_clock::now() - start > kScanBudget)
			break;
	}
	if (coverDirty)
		ResolveCover();
}

// stacked references (Embers XD puts about 11 on the Dragonsreach pit): one reference's copies per fuel bed - a copy whose
// footprint the copies already kept from other fires cover by CoverOverlap or more is not drawn, and a fire with half or
// more of its copies covered is not drawn at all; the larger bed first, then the lowest FormID, so the answer does not
// depend on the order the references loaded in. Runs when a fire's 3D loads or goes, never per frame; one fire's own
// tiles never cover each other
void VolumetricFire::ResolveCover()
{
	coverDirty = false;
	// how much of volume a's footprint lies inside volume b's (squares across the narrower side, turn ignored - the kinds are
	// near-round), for flames standing on the same bed (bottoms within half a flame's height)
	auto inside = [](const Tracked::Volume& a, const Tracked::Volume& b) {
		if (std::abs(a.bottom.z - b.bottom.z) > 0.5f * std::max(a.size.z, b.size.z))
			return 0.0f;
		const float ha = 0.5f * std::min(a.size.x, a.size.y), hb = 0.5f * std::min(b.size.x, b.size.y);
		const float ox = std::max(0.0f, std::min(a.bottom.x + ha, b.bottom.x + hb) - std::max(a.bottom.x - ha, b.bottom.x - hb));
		const float oy = std::max(0.0f, std::min(a.bottom.y + ha, b.bottom.y + hb) - std::max(a.bottom.y - ha, b.bottom.y - hb));
		return (ox * oy) / std::max(4.0f * ha * ha, 1.0f);
	};
	std::vector<RE::FormID> ids;
	ids.reserve(tracked.size());
	for (auto& [id, fire] : tracked) {
		if (!fire.torch && !fire.suppressed && !fire.volumes.empty())
			ids.push_back(id);
	}
	// one reference's copies per fuel bed: the fire with the most bed shapes (logs, coals) first - Embers XD sets a log fire
	// and small flame-only fires on one pit - then the lower FormID; the same order whatever order the 3D loaded in
	std::sort(ids.begin(), ids.end(), [&](RE::FormID a, RE::FormID b) {
		const size_t ba = tracked[a].bed.size(), bb = tracked[b].bed.size();
		return ba != bb ? ba > bb : a < b;
	});
	struct Kept
	{
		RE::FormID id;
		const Tracked::Volume* v;
	};
	std::vector<Kept> kept;
	int covered = 0;
	for (const auto id : ids) {
		auto& fire = tracked[id];
		std::string shares;
		bool anyShare = false;
		for (auto& v : fire.volumes) {
			// how much of this copy the kept copies of other fires cover together (two references' copies on one hearth
			// interleave: none covers a copy alone, but together they do)
			float coveredShare = 0.0f;
			v.coverers.clear();
			for (const auto& k : kept) {
				if (k.id == id)
					continue;
				if (const float share = inside(v, *k.v); share > 0.0f) {
					coveredShare += share;
					auto at = std::find_if(v.coverers.begin(), v.coverers.end(), [&](const auto& c) { return c.first == k.id; });
					if (at == v.coverers.end())
						v.coverers.emplace_back(k.id, share);
					else
						at->second += share;
				}
			}
			v.covered = coveredShare > 0.0f && coveredShare >= detection.coverOverlap;  // CoverOverlap 0: any overlap, never none
			shares += std::format("{}{:.2f}", shares.empty() ? "" : " ", coveredShare);
			anyShare = anyShare || coveredShare > 0.0f;
		}
		// half or more of a fire's copies on another's bed: the whole fire is that one's (no stray copies left over)
		const auto nCovered = std::count_if(fire.volumes.begin(), fire.volumes.end(), [](const auto& v) { return v.covered; });
		if (nCovered > 0 && 2 * static_cast<size_t>(nCovered) >= fire.volumes.size()) {
			for (auto& v : fire.volumes)
				v.covered = true;
		}
		if (anyShare && coverLogged.insert(id).second)
			logger::info("[VolumetricFire] fire {:08X}: its copies covered by other fires' kept copies {} (a copy from {:.2f} not drawn; half or more covered: none){}", id, shares, detection.coverOverlap,
				std::all_of(fire.volumes.begin(), fire.volumes.end(), [](const auto& v) { return v.covered; }) ? " - none drawn" : "");
		for (auto& v : fire.volumes) {
			if (v.covered)
				covered++;
			else
				kept.push_back({ id, &v });
		}
	}
	// neighbouring fires (their copies' footprints within a copy's width of each other: two references on one hearth)
	// logged once per pair with both fires' shares, whichever was kept - a pair whose copies sit side by side logs 0.00s
	// rather than nothing, so "never deduped" and "nothing to dedupe" read differently
	auto footprint = [](const Tracked& a_fire, float pad) {
		float4 r{ FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX };
		for (const auto& v : a_fire.volumes) {
			const float h = 0.5f * std::max(v.size.x, v.size.y) + pad;
			r = { std::min(r.x, v.bottom.x - h), std::min(r.y, v.bottom.y - h), std::max(r.z, v.bottom.x + h), std::max(r.w, v.bottom.y + h) };
		}
		return r;
	};
	for (size_t i = 0; i < ids.size(); i++) {
		const auto& a = tracked[ids[i]];
		const float4 fa = footprint(a, 0.5f * a.volumes.front().size.x);
		for (size_t j = i + 1; j < ids.size(); j++) {
			const auto& b = tracked[ids[j]];
			const float4 fb = footprint(b, 0.5f * b.volumes.front().size.x);
			if (fa.z < fb.x || fb.z < fa.x || fa.w < fb.y || fb.w < fa.y)
				continue;
			const uint64_t key = (static_cast<uint64_t>(ids[i]) << 32) | ids[j];
			if (!pairLogged.insert(key).second)
				continue;
			auto sharesOf = [&](const Tracked& x, const Tracked& y) {
				std::string out;
				for (const auto& v : x.volumes) {
					float share = 0.0f;
					for (const auto& w : y.volumes)
						share += inside(v, w);
					out += std::format("{}{:.2f}{}", out.empty() ? "" : " ", share, v.covered ? "*" : "");
				}
				return out;
			};
			logger::info("[VolumetricFire] fires {:08X} and {:08X} share ground: {:08X}'s copies inside {:08X}'s {}, {:08X}'s inside {:08X}'s {} (* = not drawn: from {:.2f} inside the copies kept before it)",
				ids[i], ids[j], ids[i], ids[j], sharesOf(a, b), ids[j], ids[i], sharesOf(b, a), detection.coverOverlap);
		}
	}
	// the overlap gain: how much the other drawn copies overlap each drawn copy - their boxes with the light they throw
	// around them (1.5 x the box across; the flames alone barely touch: a pit's copies add up where the eye looks through
	// several) - the brightness is shared out once here, never per frame (offline: a pit's copies 0.76 - 0.89, a single 1)
	auto flameOverlap = [](const Tracked::Volume& a, const Tracked::Volume& b) {
		const float ha = 0.75f * std::min(a.size.x, a.size.y), hb = 0.75f * std::min(b.size.x, b.size.y);
		const float ox = std::max(0.0f, std::min(a.bottom.x + ha, b.bottom.x + hb) - std::max(a.bottom.x - ha, b.bottom.x - hb));
		const float oy = std::max(0.0f, std::min(a.bottom.y + ha, b.bottom.y + hb) - std::max(a.bottom.y - ha, b.bottom.y - hb));
		const float oz = std::max(0.0f, std::min(a.bottom.z + a.size.z, b.bottom.z + b.size.z) - std::max(a.bottom.z, b.bottom.z));
		return (ox * oy) / std::max(4.0f * ha * ha, 1.0f) * oz / std::max(a.size.z, 1.0f);
	};
	for (const auto& a : kept) {
		float overlap = 0.0f;
		// a fuel-anchored fire's own copies are merged in one march by a smooth union (they do not add up): not counted
		const bool merged = tracked[a.id].merged;
		for (const auto& b : kept) {
			if (b.v != a.v && !(merged && b.id == a.id))
				overlap += flameOverlap(*a.v, *b.v);
		}

		const_cast<Tracked::Volume*>(a.v)->overlapGain = 1.0f / (1.0f + overlap);
	}
	if (covered && coveredLogged.insert(covered).second)
		logger::info("[VolumetricFire] {} volume(s) not drawn: inside another fire's (stacked references: the larger fuel bed, then the lower FormID kept)", covered);
}

// [Detection] GpuSpikeLog: this frame's probe read back from kProbeFrames frames ago (logged when that pass was slower than the
// limit), then started again for this frame. A sample not ready by then, or disjoint, is dropped
void VolumetricFire::ProbeBegin()
{
	if (detection.gpuSpikeLog <= 0.0f)
		return;
	auto context = globals::d3d::context;
	auto& p = probes[probeSlot];
	if (p.issued && p.used >= 2) {
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
		if (context->GetData(p.disjoint.get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !dj.Disjoint && dj.Frequency) {
			std::vector<uint64_t> t(p.used);
			bool ready = true;
			for (uint32_t i = 0; i < p.used && ready; i++)
				ready = context->GetData(p.stamps[i].get(), &t[i], sizeof(uint64_t), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
			if (ready) {
				auto ms = [&](uint32_t a_i) { return t[a_i + 1] > t[a_i] ? static_cast<double>(t[a_i + 1] - t[a_i]) * 1000.0 / static_cast<double>(dj.Frequency) : 0.0; };
				const double total = t.back() > t.front() ? static_cast<double>(t.back() - t.front()) * 1000.0 / static_cast<double>(dj.Frequency) : 0.0;
				if (!probeAnnounced) {
					probeAnnounced = true;
					logger::info("[VolumetricFire] GPU spike log on: a fire pass over {:.1f} ms is logged (first sample: {:.3f} ms over {} step(s))", detection.gpuSpikeLog, total, p.used - 1);
				}
				if (total > detection.gpuSpikeLog && spikeLines < kSpikeLineCap) {
					spikeLines++;
					// the CPU's time over the same step: as long as the GPU's = the CPU stalled there (a sync, a wait), the GPU
					// only waited for its commands; near 0 = the GPU itself was busy (or waiting on another engine)
					LARGE_INTEGER freq{};
					QueryPerformanceFrequency(&freq);
					auto cpuMs = [&](uint32_t a_i) {
						return a_i + 1 < p.cpu.size() && freq.QuadPart ? static_cast<double>(p.cpu[a_i + 1] - p.cpu[a_i]) * 1000.0 / static_cast<double>(freq.QuadPart) : 0.0;
					};
					std::vector<uint32_t> order(p.used - 1);
					std::iota(order.begin(), order.end(), 0u);
					const size_t top = std::min<size_t>(3, order.size());
					std::partial_sort(order.begin(), order.begin() + top, order.end(), [&](uint32_t a, uint32_t b) { return ms(a) > ms(b); });
					// the longest step also names the step before it: a stall that lands on the next stamp is attributed
					std::string longest;
					for (size_t i = 0; i < top; i++)
						longest += std::format("{}{} {:.2f} ms (cpu {:.2f} ms{})", i ? "; " : "", p.labels[order[i]], ms(order[i]), cpuMs(order[i]),
							i ? std::string{} : (order[i] ? ", previous step: " + p.labels[order[i] - 1] : std::string{ ", the first step" }));
					logger::info("[VolumetricFire] GPU spike: frame {} fire pass {:.2f} ms over {} step(s); longest: {}; kinds loading: {}; bisect {}", p.frame, total, p.used - 1, longest,
						p.loading.empty() ? "none" : p.loading, settings.SpikeBisect);
					if (spikeLines == kSpikeLineCap)
						logger::info("[VolumetricFire] GPU spike log: {} lines, the cap - no further spike is logged until the game restarts", kSpikeLineCap);
				}
			}
		}
	}
	p.issued = false;
	p.used = 0;
	p.labels.clear();
	p.cpu.clear();
	if (!p.disjoint) {
		D3D11_QUERY_DESC desc{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
		if (FAILED(globals::d3d::device->CreateQuery(&desc, p.disjoint.put())))
			return;
	}
	p.frame = frameIndex;
	p.loading.clear();
	for (auto& k : kinds) {
		if (k.pending.valid() && k.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
			p.loading += (p.loading.empty() ? "" : ", ") + k.name;
	}
	context->Begin(p.disjoint.get());
	p.issued = true;
	ProbeStamp("setup");
}

// a timestamp: the step from here to the next stamp is a_label's
void VolumetricFire::ProbeStamp(std::string a_label)
{
	auto& p = probes[probeSlot];
	if (detection.gpuSpikeLog <= 0.0f || !p.issued || p.used >= 256)
		return;
	if (p.used == p.stamps.size()) {
		D3D11_QUERY_DESC desc{ D3D11_QUERY_TIMESTAMP, 0 };
		winrt::com_ptr<ID3D11Query> query;
		if (FAILED(globals::d3d::device->CreateQuery(&desc, query.put())))
			return;
		p.stamps.push_back(std::move(query));
	}
	globals::d3d::context->End(p.stamps[p.used].get());
	LARGE_INTEGER now{};
	QueryPerformanceCounter(&now);
	p.cpu.push_back(now.QuadPart);
	p.labels.push_back(std::move(a_label));
	p.used++;
}

void VolumetricFire::ProbeEnd()
{
	auto& p = probes[probeSlot];
	if (detection.gpuSpikeLog <= 0.0f || !p.issued)
		return;
	ProbeStamp("end");
	globals::d3d::context->End(p.disjoint.get());
	probeSlot = (probeSlot + 1) % kProbeFrames;
}

void VolumetricFire::DrawFires()
{
	drawnLastFrame = 0;
	if (!loaded || !settings.Enabled || REL::Module::IsVR()) {
		if (!tracked.empty()) {
			UnhideAll();
			tracked.clear();
		}
		// switched off: nothing queued meanwhile; one sweep when it is switched on again
		{
			std::lock_guard lock(incomingLock);
			incoming.clear();
		}
		work.clear();
		retry.clear();
		queuedAt.clear();
		needSweep = true;
		listening = false;
		ReleaseKinds(false);
		return;
	}
	if (!kindsLoaded)
		LoadKinds();
	if (kinds.empty() || !fireCB || !fireVS || !firePS) {
		// no fire data installed: nothing is scanned, queued or drawn
		listening = false;
		if (!tracked.empty()) {
			UnhideAll();
			tracked.clear();
		}
		return;
	}
	listening = true;
	if (globals::state->IsFullScreenMenuOpen())
		return;
	Sanitize();

	clockSeconds += globals::game::deltaTime ? static_cast<double>(*globals::game::deltaTime) : 1.0 / 60.0;

	// Each Fire's Own Flame changed (the menu, a settings load or DevBench's set): the volumes are placed when a fire's 3D
	// loads, so every fire is placed again for the other look
	if (settings.Translated != appliedTranslated) {
		appliedTranslated = settings.Translated;
		const size_t count = tracked.size();
		UnhideAll();
		tracked.clear();
		selectState.clear();
		logged.clear();
		needSweep = true;
		logger::info("[VolumetricFire] Each Fire's Own Flame {}: {} fire(s) placed again", appliedTranslated ? "on" : "off", count);
	}

	frameIndex++;
	globals::profiler->BeginPass("VolumetricFire::Scan");
	ScanFires();
	globals::profiler->EndPass();

	// the nearest fires within range, with their boxes; the others show their mesh flames
	const auto& fb = globals::game::frameBufferCached;
	const float4 eye4 = fb.GetCameraPosAdjust();
	const RE::NiPoint3 eye{ eye4.x, eye4.y, eye4.z };

	struct Draw
	{
		Tracked* fire;
		RE::FormID fireId = 0;
		float distance;
		RE::NiPoint3 bottom;  // world
		float3 size;
		float yaw;
		float phase;
		float gain;            // this volume's own brightness: copies along a hearth are not one even band
		bool isSmall = false;  // a torch: its own budget
		bool fadeLo = false;   // a line's end piece: fade toward its y = 0 / y = 1 end
		bool fadeHi = false;
		uint32_t kind = 0;  // what is drawn: the kind and the look read off the cards
		float speed = 1.0f;
		float fireGain = 1.0f;
		float3 tint = { 1.0f, 1.0f, 1.0f };
		bool merged = false;  // a fuel-anchored fire's copy: marched with the fire's other copies (a smooth union)
		float blend = 0.0f;
	};
	// what competes for the fire limits: each fire as a whole (all its volumes, its flames hidden or shown together)
	struct Unit
	{
		float distance = 0.0f;
		float rank = 0.0f;  // the distance, a drawn fire's shortened by the keep band
		bool isSmall = false;
		std::vector<Draw> draws;
		std::vector<Tracked*> fires;
	};
	std::vector<Unit> units;
	std::vector<Tracked*> suppressed;  // fires another reference draws: their flames hidden while fires are drawn
	const float sizeScale = settings.SizeScale / kDefaultSize;
	for (auto& [id, fire] : tracked) {
		if (fire.stale || !Alive(fire) || !InScene(fire)) {
			SetCardsHidden(fire, false);
			continue;
		}
		const float distance = fire.centre.GetDistance(eye);
		const bool allCovered = !fire.volumes.empty() && std::all_of(fire.volumes.begin(), fire.volumes.end(), [](const auto& v) { return v.covered; });
		if (fire.suppressed || allCovered) {
			if (distance <= settings.MaxDistance)
				suppressed.push_back(&fire);
			else
				SetCardsHidden(fire, false);
			continue;
		}
		if (fire.volumes.empty() || distance > (fire.torch ? settings.SmallDistance : settings.MaxDistance)) {
			SetCardsHidden(fire, false);
			continue;
		}
		Unit u;
		u.distance = distance;
		u.isSmall = fire.torch;
		u.fires.push_back(&fire);
		for (auto& v : fire.volumes) {
			if (v.covered)
				continue;
			Draw d;
			d.fire = &fire;
			d.fireId = id;
			d.distance = distance;
			d.bottom = v.bottom;
			d.size = { v.size.x * sizeScale, v.size.y * sizeScale, v.size.z * sizeScale };
			d.yaw = v.yaw;
			d.phase = v.phase;
			d.gain = v.gain * v.overlapGain;
			d.isSmall = fire.torch;
			d.fadeLo = v.fadeLo;
			d.fadeHi = v.fadeHi;
			d.kind = v.kind;
			d.speed = fire.speed;
			d.fireGain = fire.gain;
			d.tint = fire.tint;
			d.merged = fire.merged;
			d.blend = fire.blend;
			u.draws.push_back(d);
		}
		units.push_back(std::move(u));
	}
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (!main.texture || !main.RTV)
		return;
	D3D11_TEXTURE2D_DESC mainDesc{};
	main.texture->GetDesc(&mainDesc);
	if (mainDesc.Width == 0 || mainDesc.Height == 0)
		return;
	const float2 dyn = Util::ConvertToDynamic(float2{ static_cast<float>(mainDesc.Width), static_cast<float>(mainDesc.Height) });
	const Matrix& viewProj = fb.GetCameraViewProj();
	// a box's screen rectangle: its silhouette cut at the near plane (a box around or behind the camera is cut there, not
	// made the whole screen); false = off screen
	auto screenRect = [&](const float4& a_boxCenter, const float3& a_size, float a_c, float a_s, D3D11_RECT& rect) {
		constexpr float kNear = 1.0f;
		float4 h[8];
		for (int i = 0; i < 8; i++) {
			const float lx = ((i & 1) ? 0.5f : -0.5f) * a_size.x, ly = ((i & 2) ? 0.5f : -0.5f) * a_size.y, lz = (i & 4) ? a_size.z : 0.0f;
			const float3 p{ a_boxCenter.x + a_c * lx - a_s * ly, a_boxCenter.y + a_s * lx + a_c * ly, a_boxCenter.z + lz };
			h[i] = float4::Transform(float4{ p.x, p.y, p.z, 1.0f }, viewProj.Transpose());
		}
		float2 pts[20];
		int n = 0;
		for (int i = 0; i < 8; i++) {
			if (h[i].w > kNear)
				pts[n++] = { h[i].x / h[i].w, h[i].y / h[i].w };
		}
		// the 12 edges: where one crosses the near plane, the crossing point
		for (int i = 0; i < 8; i++) {
			for (int bit = 1; bit < 8; bit <<= 1) {
				const int j = i | bit;
				if (j == i || ((h[i].w > kNear) == (h[j].w > kNear)))
					continue;
				const float t = (kNear - h[i].w) / (h[j].w - h[i].w);
				const float4 q{ h[i].x + t * (h[j].x - h[i].x), h[i].y + t * (h[j].y - h[i].y), 0.0f, kNear };
				pts[n++] = { q.x / kNear, q.y / kNear };
			}
		}
		if (n < 3)
			return false;
		float2 smin{ FLT_MAX, FLT_MAX }, smax{ -FLT_MAX, -FLT_MAX };
		for (int i = 0; i < n; i++) {
			smin = { std::min(smin.x, pts[i].x), std::min(smin.y, pts[i].y) };
			smax = { std::max(smax.x, pts[i].x), std::max(smax.y, pts[i].y) };
		}
		if (smax.x < -1.0f || smin.x > 1.0f || smax.y < -1.0f || smin.y > 1.0f)
			return false;
		rect.left = static_cast<LONG>(std::floor((std::clamp(smin.x, -1.0f, 1.0f) * 0.5f + 0.5f) * dyn.x));
		rect.right = static_cast<LONG>(std::ceil((std::clamp(smax.x, -1.0f, 1.0f) * 0.5f + 0.5f) * dyn.x));
		rect.top = static_cast<LONG>(std::floor((0.5f - std::clamp(smax.y, -1.0f, 1.0f) * 0.5f) * dyn.y));
		rect.bottom = static_cast<LONG>(std::ceil((0.5f - std::clamp(smin.y, -1.0f, 1.0f) * 0.5f) * dyn.y));
		return true;
	};
	// a translated fire's textures, read off its own cards' materials (the game keeps them loaded with the mesh): t4..t7 = the
	// main card's texture and palette, the second card's (the main card's again when it has none: weight 0, never sampled)
	// a_second: whether the second card's own texture and palette are both there (it is drawn then)
	auto lookTextures = [](const Tracked& a_fire, ID3D11ShaderResourceView* a_out[4], bool* a_second = nullptr) {
		auto srv = [](const RE::NiPointer<RE::NiSourceTexture>& a_tex) -> ID3D11ShaderResourceView* {
			return a_tex && a_tex->rendererTexture ? a_tex->rendererTexture->resourceView : nullptr;
		};
		for (int i = 0; i < 2; i++) {
			a_out[2 * i] = a_out[2 * i + 1] = nullptr;
			auto geom = i < a_fire.lookLayers && a_fire.lookShape[i] ? a_fire.lookShape[i]->AsGeometry() : nullptr;
			auto prop = geom ? geom->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
			auto effect = prop ? netimmerse_cast<RE::BSEffectShaderProperty*>(prop) : nullptr;
			auto material = effect ? static_cast<RE::BSEffectShaderMaterial*>(effect->GetMaterial()) : nullptr;
			if (material) {
				a_out[2 * i] = srv(material->sourceTexture);
				a_out[2 * i + 1] = srv(material->greyscaleTexture);
			}
		}
		const bool second = a_out[2] && a_out[3];
		if (a_second)
			*a_second = second;
		if (!second)
			a_out[2] = a_out[0], a_out[3] = a_out[1];
		return a_out[0] && a_out[1];
	};
	std::vector<Draw> draws;
	// which fires are drawn: the nearest, up to Max Fires (Max Torches) and Max Volumes copies. A fire drawn now counts as
	// kKeepBand nearer, so another must be clearly nearer to take its place, and a fire changes side only after
	// kSwitchFrames frames wanting to - standing still or walking past a hall never swaps a fire back and forth; a fire
	// not seen last frame is decided at once
	for (auto& u : units) {
		auto& st = selectState[u.draws.front().fireId];
		const bool fresh = st.lastFrame + 1 != frameIndex;
		u.rank = (!fresh && st.drawn) ? u.distance / (1.0f + kKeepBand) : u.distance;
	}
	// ties by the first fire's FormID-ordered position, so the choice does not depend on map order
	std::stable_sort(units.begin(), units.end(), [](const Unit& a, const Unit& b) { return a.rank < b.rank; });
	int smallWanted = 0, largeWanted = 0, volumesWanted = 0;
	// what is drawn this frame, counted on its own: a fire still drawn through its switch delay counts too, so a fresh fire
	// taking the budget never makes the frame draw past Max Fires / Max Volumes (the retained fire yields instead)
	int smallDrawn = 0, largeDrawn = 0, volumesDrawn = 0;
	// the cards are hidden after the marches, only for fires whose march was submitted (a box off screen, or a march skipped,
	// leaves the mesh flames); every return below goes through this
	std::vector<const Unit*> admitted;
	std::unordered_set<RE::FormID> submitted;
	struct HideAfterDraw
	{
		std::function<void()> run;
		~HideAfterDraw() { run(); }
	} hideAfterDraw{ [&] {
		bool largeSubmitted = false;
		for (auto* u : admitted) {
			const bool drew = std::any_of(u->draws.begin(), u->draws.end(), [&](const Draw& d) { return submitted.contains(d.fireId); });
			largeSubmitted = largeSubmitted || (drew && !u->isSmall);
			for (auto* f : u->fires)
				SetCardsHidden(*f, settings.HideFlameCards && drew);
		}
		// a covered fire: while a fire covering it draws; a table "suppress" fire (another reference draws it, unnamed):
		// while a large fire draws
		for (auto* f : suppressed) {
			// (covered: ResolveCover's rule - a copy covered from CoverOverlap, half or more of them the whole fire - counting only
			// the fires that drew this frame)
			auto coveredNow = [&](const Tracked& a_fire) {
				size_t n = 0;
				for (const auto& v : a_fire.volumes) {
					float share = 0.0f;
					for (const auto& [id, s] : v.coverers)
						share += submitted.contains(id) ? s : 0.0f;
					n += share > 0.0f && share >= detection.coverOverlap;
				}
				return n > 0 && 2 * n >= a_fire.volumes.size();
			};
			const bool drawnForIt = f->suppressed ? largeSubmitted : coveredNow(*f);
			SetCardsHidden(*f, settings.HideFlameCards && drawnForIt);
		}
	} };
	for (auto& u : units) {
		const RE::FormID fid = u.draws.front().fireId;
		const int n = static_cast<int>(u.draws.size());
		const bool want = u.isSmall ? smallWanted < settings.MaxSmallFires : (largeWanted < settings.MaxFires && volumesWanted + n <= settings.MaxVolumes);
		if (want && u.isSmall)
			smallWanted++;
		else if (want) {
			largeWanted++;
			volumesWanted += n;
		}
		auto& st = selectState[fid];
		const bool fresh = st.lastFrame + 1 != frameIndex;
		const bool was = !fresh && st.drawn;
		st.lastFrame = frameIndex;
		if (fresh || want == st.drawn) {
			st.drawn = want;
			st.run = 0;
		} else if (++st.run >= kSwitchFrames) {
			st.drawn = want;
			st.run = 0;
		}
		if (!u.isSmall && st.drawn != was && !fresh)
			logger::info("[VolumetricFire] fire {:08X} {}: {:.0f} units away ({} volume(s); nearest {} of {} volumes wanted)", fid,
				st.drawn ? "drawn again" : "keeps its mesh flames", u.distance, n, volumesWanted, settings.MaxVolumes);
		// a kind whose frames are not resident yet (its load is running) keeps the mesh flames until they are
		// (a translated fire: while its own cards' textures are there to sample)
		bool draw = st.drawn && (u.isSmall ? smallDrawn < settings.MaxSmallFires : (largeDrawn < settings.MaxFires && volumesDrawn + n <= settings.MaxVolumes));
		for (size_t i = 0; draw && i < u.draws.size(); i++) {
			ID3D11ShaderResourceView* look[4]{};
			draw = KindReady(u.draws[i].kind) && (!kinds[u.draws[i].kind].translated || (translatedPS && lookTextures(*u.draws[i].fire, look)));
		}
		if (draw) {
			draws.insert(draws.end(), u.draws.begin(), u.draws.end());
			admitted.push_back(&u);
			if (u.isSmall)
				smallDrawn++;
			else {
				largeDrawn++;
				volumesDrawn += n;
			}
		} else {
			for (auto* f : u.fires)
				SetCardsHidden(*f, false);
		}
	}
	// nearest first again (the far-to-near order below reverses it)
	std::stable_sort(draws.begin(), draws.end(), [](const Draw& a, const Draw& b) { return a.distance < b.distance; });
	ReleaseKinds(true);
	if (draws.empty())
		return;

	// far to near: each pass blends over the ones behind it
	std::reverse(draws.begin(), draws.end());

	// one march per fire: its copies (same kind) in one box around them all - overlapping copies are marched once
	struct March
	{
		uint32_t kind = 0;
		RE::FormID fireId = 0;
		float speed = 1.0f, phase = 0.0f, fireGain = 1.0f;
		float3 tint{ 1.0f, 1.0f, 1.0f };
		bool isSmall = false, fadeLo = false, fadeHi = false;
		float blend = 0.0f;
		std::vector<const Draw*> copies;
	};
	std::vector<March> marches;
	std::unordered_map<RE::FormID, size_t> mergedMarch;  // a fuel-anchored fire's one march
	for (auto& d : draws) {                              // far to near
		// a fuel-anchored fire: its copies (the body and the licks inside it) in one march - one box (the body's), one frame,
		// merged by a smooth union - so they read as one fire burning together
		// (a translated kind's march draws one copy: its copies stay separate marches)
		if (d.merged && d.kind < kinds.size() && !kinds[d.kind].translated) {
			if (auto it = mergedMarch.find(d.fireId); it != mergedMarch.end() && marches[it->second].kind == d.kind && marches[it->second].copies.size() < static_cast<size_t>(kMaxCopies)) {
				marches[it->second].copies.push_back(&d);
				continue;
			}
			mergedMarch[d.fireId] = marches.size();
		}
		// each copy marched in its own box (one box around a fire's copies marched mostly empty air: about 3x the cost) and
		// at its own point of the loop (copies sharing one frame pulsed together)
		{
			March m;
			m.kind = d.kind;
			m.fireId = d.fireId;
			m.speed = d.speed;
			m.phase = d.phase;
			m.fireGain = d.fireGain;
			m.tint = d.tint;
			m.isSmall = d.isSmall;
			m.fadeLo = d.fadeLo;
			m.fadeHi = d.fadeHi;
			m.blend = d.merged ? d.blend : 0.0f;
			marches.push_back(std::move(m));
		}
		marches.back().copies.push_back(&d);
	}

	bool half = settings.HalfResolution && compositePS;
	if (half) {
		D3D11_TEXTURE2D_DESC want{};
		want.Width = (mainDesc.Width + 1) / 2;
		want.Height = (mainDesc.Height + 1) / 2;
		D3D11_TEXTURE2D_DESC have{};
		if (fireTexture)
			fireTexture->GetDesc(&have);
		if (!fireTexture || have.Width != want.Width || have.Height != want.Height) {
			fireTexture = nullptr, fireRTV = nullptr, fireSRV = nullptr;
			want.MipLevels = 1;
			want.ArraySize = 1;
			want.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			want.SampleDesc.Count = 1;
			want.Usage = D3D11_USAGE_DEFAULT;
			want.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			auto device = globals::d3d::device;
			// a failure (out of video memory) draws at full resolution this frame and tries again on the next size change
			if (FAILED(device->CreateTexture2D(&want, nullptr, fireTexture.put())) || FAILED(device->CreateRenderTargetView(fireTexture.get(), nullptr, fireRTV.put())) ||
				FAILED(device->CreateShaderResourceView(fireTexture.get(), nullptr, fireSRV.put()))) {
				fireTexture = nullptr, fireRTV = nullptr, fireSRV = nullptr;
				logger::warn("[VolumetricFire] half-resolution target {} x {} could not be created: marching at full resolution", want.Width, want.Height);
			} else {
				Util::SetResourceName(fireTexture.get(), "VolumetricFire::HalfRes");
				logger::info("[VolumetricFire] half-resolution target {} at {} x {} (was {} x {})", have.Width ? "re-created" : "created", want.Width, want.Height, have.Width, have.Height);
			}
		}
		half = fireRTV && fireSRV;
	}
	const float2 target = half ? float2{ std::ceil(dyn.x * 0.5f), std::ceil(dyn.y * 0.5f) } : dyn;

	Effects11Util::D3D11FullStateBackup backup;
	backup.Save(context);

	globals::profiler->BeginPass("VolumetricFire");
	ProbeBegin();

	D3D11_VIEWPORT viewport{ 0.0f, 0.0f, target.x, target.y, 0.0f, 1.0f };
	context->RSSetViewports(1, &viewport);
	context->RSSetState(rasterState.get());
	ID3D11RenderTargetView* rtv = half ? fireRTV.get() : main.RTV;
	if (half) {
		const float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		context->ClearRenderTargetView(rtv, clear);
	}
	context->OMSetRenderTargets(1, &rtv, nullptr);
	context->OMSetBlendState(half ? accumulateState.get() : blendState.get(), nullptr, 0xFFFFFFFF);
	context->OMSetDepthStencilState(depthState.get(), 0);
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
	context->VSSetShader(fireVS.get(), nullptr, 0);
	context->PSSetShader(firePS.get(), nullptr, 0);
	ID3D11Buffer* frameBuffer = *globals::game::perFrame.get();
	context->PSSetConstantBuffers(12, 1, &frameBuffer);
	ID3D11Buffer* cb = fireCB->CB();
	context->PSSetConstantBuffers(0, 1, &cb);
	ID3D11SamplerState* sampler = volumeSampler.get();
	context->PSSetSamplers(0, 1, &sampler);
	ID3D11ShaderResourceView* depthSRV = Util::GetCurrentSceneDepthSRV(false);

	bool anyDrawn = false;
	D3D11_RECT drawnRect{ LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN };  // around every march: the composite runs only there
	for (auto& m : marches) {
		if (m.kind >= kinds.size() || (!kinds[m.kind].translated && kinds[m.kind].frames.empty()))
			continue;
		const auto& kind = kinds[m.kind];
		if (kind.translated) {
			// the fire's own flame card(s) as the volume (TranslatedPS): one copy, in its own box
			const auto& d0 = *m.copies.front();
			const Tracked& f = *d0.fire;
			ID3D11ShaderResourceView* look[4]{};
			bool hasSecond = false;
			if (!translatedPS || f.lookLayers < 1 || !lookTextures(f, look, &hasSecond))
				continue;
			FireCB data{};
			const float c0 = std::cos(d0.yaw), s0 = std::sin(d0.yaw);
			data.BoxCenter = { d0.bottom.x - eye.x, d0.bottom.y - eye.y, d0.bottom.z - eye.z, c0 };
			data.BoxSize = { d0.size.x, d0.size.y, d0.size.z, s0 };
			data.Screen = { target.x, target.y, 1.0f / target.x, 1.0f / target.y };
			const bool second = f.lookLayers > 1 && hasSecond && f.lookShape[1] != f.lookShape[0];  // its own card
			// a layer's values: P[slot] window, +1 alpha ramp, +2 red ramp, +3 loop position / mult / aspect / atlas, +4 base / weight
			auto layer = [&](int a_i, int a_slot, float a_weight) {
				const auto& lk = f.look[a_i];
				const double loop = (clockSeconds + d0.phase) / lk.period + 0.29 * a_i;  // period never 0 (the reader)

				data.P[a_slot] = lk.window;
				data.P[a_slot + 1] = lk.alpha;
				data.P[a_slot + 2] = lk.red;
				data.P[a_slot + 3] = { static_cast<float>(loop - std::floor(loop)), lk.mult, lk.aspect, lk.particles ? 1.0f : 0.0f };
				data.P[a_slot + 4] = { lk.baseRed, lk.baseAlpha, a_weight * d0.gain, 0.0f };
			};
			layer(0, 0, 1.0f);
			if (second)
				layer(1, 5, kind.secondWeight);
			// Intensity scales the translated look as it does the baked one (its default is 1x)
			const float intensity = settings.Intensity / 0.19f;
			data.P[10] = { kind.translatedLook.x * intensity, kind.translatedLook.y * settings.FlameOpacity,
				kind.translatedLook.z * settings.FlameOpacity * settings.DarkShading, kind.translatedLook.w };
			// across the card: horizontal, toward the camera's right as it looks at the fire (the game turns its cards to the camera)
			float2 toBox{ d0.bottom.x - eye.x, d0.bottom.y - eye.y };
			const float toBoxLength = std::max(std::sqrt(toBox.x * toBox.x + toBox.y * toBox.y), 1e-3f);
			data.Grad[0] = { toBox.y / toBoxLength, -toBox.x / toBoxLength, settings.Highlight, 0.0f };
			D3D11_RECT rect{};
			if (!screenRect(data.BoxCenter, d0.size, c0, s0, rect))
				continue;
			const float share = static_cast<float>((rect.right - rect.left) * (rect.bottom - rect.top)) / std::max(dyn.x * dyn.y, 1.0f);
			const float stepScale = std::clamp(std::sqrt(share / kCloseShare), 1.0f, kCloseStepMax);
			if (stepScale > 1.0f && closeLogged.insert(m.fireId).second)
				logger::info("[VolumetricFire] fire {:08X}: a copy's box covers {:.2f} of the screen, marched at {:.1f}x the step", m.fireId, share, stepScale);
			// the card is extruded along the view: the step need only follow the round envelope and the height (a twelfth of the
			// flame's half-width at Medium)
			const float dt = std::max(0.5f * d0.size.x * kStepVox[std::clamp(settings.Quality, 0, 3)] / 15.0f * stepScale, 0.5f);
			const float diagonal = std::sqrt(d0.size.x * d0.size.x + d0.size.y * d0.size.y + d0.size.z * d0.size.z);
			data.P[11] = { 0.0f, half ? 2.0f : 1.0f, dt, std::clamp(diagonal / dt + 8.0f, 16.0f, 256.0f) };
			data.Misc = { 0.0f, 0.0f, 0.0f, static_cast<float>(globals::state->frameCount % 64u) };
			fireCB->Update(data);
			drawnRect = { std::min(drawnRect.left, rect.left), std::min(drawnRect.top, rect.top), std::max(drawnRect.right, rect.right), std::max(drawnRect.bottom, rect.bottom) };
			if (half)
				rect = { rect.left / 2, rect.top / 2, (rect.right + 1) / 2, (rect.bottom + 1) / 2 };
			context->RSSetScissorRects(1, &rect);
			if (detection.gpuSpikeLog > 0.0f) {
				// the spike log: each card texture's size and format, once
				for (auto* srv : look) {
					if (!srv || !textureLogged.insert(srv).second)
						continue;
					winrt::com_ptr<ID3D11Resource> res;
					srv->GetResource(res.put());
					D3D11_TEXTURE2D_DESC td{};
					if (auto tex = res.try_as<ID3D11Texture2D>())
						tex->GetDesc(&td);
					logger::info("[VolumetricFire] fire {:08X}: card texture {:p} {}x{}, {} mip(s), format {}, usage {}, misc {:#x}", m.fireId, static_cast<void*>(srv), td.Width,
						td.Height, td.MipLevels, static_cast<int>(td.Format), static_cast<int>(td.Usage), td.MiscFlags);
				}
			}
			if (detection.gpuSpikeLog > 0.0f)  // the label only when a probe can use it
				ProbeStamp(std::format("{:08X} translated {}x{}", m.fireId, rect.right - rect.left, rect.bottom - rect.top));
			context->PSSetShader(translatedPS.get(), nullptr, 0);
			ID3D11SamplerState* samplers[2]{ volumeSampler.get(), cardSampler.get() };
			context->PSSetSamplers(0, 2, samplers);
			context->PSSetShaderResources(0, 1, &depthSRV);
			// the spike bisect: 1 the draw without the card textures (unbound: they read 0), 2 no draw
			ID3D11ShaderResourceView* none[4]{};
			context->PSSetShaderResources(4, 4, settings.SpikeBisect == 1 ? none : look);
			if (settings.SpikeBisect != 2)
				context->Draw(3, 0);
			if (detection.gpuSpikeLog > 0.0f)  // the label only when a probe can use it
				ProbeStamp(std::format("after {:08X}", m.fireId));
			context->PSSetShaderResources(4, 4, none);
			context->PSSetShader(firePS.get(), nullptr, 0);
			drawnLastFrame++;
			anyDrawn = true;
			submitted.insert(m.fireId);
			continue;
		}
		// the two frames either side of this moment and the blend between them (the data keeps every other simulated frame)
		// (a negative phase from a pack wraps round: never a negative frame)
		const uint32_t count = static_cast<uint32_t>(kind.frameCount);
		if (count == 0 || kind.frames.size() < count * (1u + kind.hasAux + kind.hasColour))
			continue;
		double t = std::fmod((clockSeconds * m.speed + m.phase) * kind.fps, static_cast<double>(count));
		if (!(t >= 0.0))
			t = t < 0.0 ? t + count : 0.0;
		const uint32_t frame = std::min(static_cast<uint32_t>(t), count - 1);
		const uint32_t next = (frame + 1) % count;
		const float blend = static_cast<float>(t - std::floor(t));

		FireCB data{};
		// the box around every copy (world axes), and each copy's own box
		float3 lo{ FLT_MAX, FLT_MAX, FLT_MAX }, hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
		float voxel = FLT_MAX, gainMax = 0.0f;
		for (size_t i = 0; i < m.copies.size() && i < kMaxCopies; i++) {
			const auto& d = *m.copies[i];
			const float c = std::cos(d.yaw), s = std::sin(d.yaw);
			const float ex = 0.5f * (std::abs(c) * d.size.x + std::abs(s) * d.size.y), ey = 0.5f * (std::abs(s) * d.size.x + std::abs(c) * d.size.y);
			lo = { std::min(lo.x, d.bottom.x - ex), std::min(lo.y, d.bottom.y - ey), std::min(lo.z, d.bottom.z) };
			hi = { std::max(hi.x, d.bottom.x + ex), std::max(hi.y, d.bottom.y + ey), std::max(hi.z, d.bottom.z + d.size.z) };
			voxel = std::min(voxel, d.size.z / kind.resolution.z);
			gainMax = std::max(gainMax, d.gain);
			data.CopyA[i] = { d.bottom.x - eye.x, d.bottom.y - eye.y, d.bottom.z - eye.z, c };
			data.CopyB[i] = { d.size.x, d.size.y, d.size.z, s };
			// the look's per-cm values stay per source cm: cm of the source volume per game unit at this copy's size
			data.CopyC[i] = { kind.resolution.z * kind.voxelCm / std::max(d.size.z, 1.0f), d.gain, 0.0f, 0.0f };
		}
		const float3 size{ hi.x - lo.x, hi.y - lo.y, hi.z - lo.z };
		// the march's box: a single copy's own (turned) box, else the box around the copies (world axes)
		const bool single = m.copies.size() == 1;
		const auto& d0 = *m.copies.front();
		const float c0 = single ? std::cos(d0.yaw) : 1.0f, s0 = single ? std::sin(d0.yaw) : 0.0f;
		const float3 boxSize = single ? d0.size : size;
		if (single)
			data.BoxCenter = { d0.bottom.x - eye.x, d0.bottom.y - eye.y, d0.bottom.z - eye.z, c0 };
		else
			data.BoxCenter = { 0.5f * (lo.x + hi.x) - eye.x, 0.5f * (lo.y + hi.y) - eye.y, lo.z - eye.z, 1.0f };
		data.BoxSize = { boxSize.x, boxSize.y, boxSize.z, s0 };
		data.VolRes = { kind.resolution.x, kind.resolution.y, kind.resolution.z, 0.0f };
		data.Screen = { target.x, target.y, 1.0f / target.x, 1.0f / target.y };
		for (int i = 0; i < 8; i++)
			data.P[i] = kind.p[i];
		data.P[0].w *= settings.Intensity * m.fireGain;
		data.P[3].w *= settings.FlameOpacity;
		data.P[10] = { kind.cool.x * settings.FlameOpacity * settings.DarkShading, kind.cool.y, kind.cool.z, kMaxLod };
		data.P[1].y = kind.plain ? 0.0f : std::max(settings.CoreBoost, 0.0f);  // the hot core
		// the cards' emissive hue, a quarter of the way: a blue or green fire mod reads as such, a white one changes nothing
		// (a plain kind keeps its own colour: a pinkish card hue turned its flame pink)
		const float3 tint = kind.plain ? float3{ 1.0f, 1.0f, 1.0f } : float3{ 0.75f + 0.25f * m.tint.x, 0.75f + 0.25f * m.tint.y, 0.75f + 0.25f * m.tint.z };
		// the highlight roll-off applies to every kind (a plain kind's cores clipped to white without it); a kind may set its own
		data.P[8] = { kind.highlight >= 0.0f ? std::min(kind.highlight, 64.0f) : settings.Highlight, tint.x, tint.y, tint.z };
		data.P[11] = { kind.plain ? 1.0f : 0.0f, half ? 2.0f : 1.0f, static_cast<float>(m.copies.size()), voxel };
		data.P[9] = { settings.TopFade, Util::IsInterior() ? settings.IndoorSmoke : 1.0f, 0.0f, 0.0f };
		// the box's screen rectangle (its silhouette cut at the near plane)
		D3D11_RECT rect{};
		if (!screenRect(data.BoxCenter, boxSize, c0, s0, rect))
			continue;  // off screen
		// a box filling much of the screen (the camera beside or inside a fire) is marched at a longer step: a quarter
		// of the screen and more otherwise costs milliseconds, every pixel stepping through the whole box
		const float share = static_cast<float>((rect.right - rect.left) * (rect.bottom - rect.top)) / std::max(dyn.x * dyn.y, 1.0f);
		const float stepScale = std::clamp(std::sqrt(share / kCloseShare), 1.0f, kCloseStepMax);
		if (stepScale > 1.0f && closeLogged.insert(m.fireId).second)
			logger::info("[VolumetricFire] fire {:08X}: a copy's box covers {:.2f} of the screen, marched at {:.1f}x the step", m.fireId, share, stepScale);
		// torches march at the low step and without the smoke shadow taps: dozens of sconces stay cheap
		const int quality = m.isSmall ? 0 : std::clamp(settings.Quality, 0, 3);
		data.P[6].x = kStepVox[quality] * stepScale;
		// enough steps for the whole box's diagonal at that step: the flame tops are never cut off
		const float diagonal = std::sqrt(boxSize.x * boxSize.x + boxSize.y * boxSize.y + boxSize.z * boxSize.z);
		data.P[6].y = std::clamp(diagonal / std::max(data.P[6].x * voxel, 1e-3f) + 8.0f, kMaxSteps[quality] / stepScale, 1024.0f);
		if (m.isSmall)
			data.P[4].w = 0.0f;
		data.P[6].z = kind.densityPeak;
		data.P[1].x = kind.flamePeak;
		for (size_t i = 0; i < kind.gradient.size(); i++)
			data.Grad[i] = kind.gradient[i];
		data.Misc = { static_cast<float>(kind.gradient.size()), blend, 0.0f, static_cast<float>(globals::state->frameCount % 64u) };
		// the optional channels and the tip motion; the scroll and the flow phase wrap without a seam (the noise repeats
		// every 64 cells; the flow's two phases crossfade)
		const bool velocity = kind.hasAux && kind.velocityMax > 0.0f;
		data.Ext[0] = { kind.hasAux ? 1.0f : 0.0f, velocity ? kind.velocityMax : 0.0f, kind.hasColour ? kind.colourMix : 0.0f, kind.hasAux ? kind.fuelGlow : 0.0f };
		data.Ext[1] = { kind.blackbody ? 1.0f : 0.0f, kind.kelvin.x, kind.kelvin.y, kind.gradientShare };
		const double clock = clockSeconds + m.phase;
		data.Ext[2] = { kind.turbulence, kind.turbulenceScale, velocity ? 0.0f : static_cast<float>(std::fmod(clock * kind.turbulenceSpeed + 6400.0, 64.0)), kind.turbulenceStart };
		data.Ext[4] = { kind.softness, m.blend, 0.0f, 0.0f };

		data.Ext[3] = { static_cast<float>(std::fmod(clock / kind.flowPeriod, 1.0) + (clock < 0.0 ? 1.0 : 0.0)), kind.flowPeriod * std::abs(kind.turbulenceSpeed), kind.turbulenceFull, kind.turbulenceOctave ? 1.0f : 0.0f };
		fireCB->Update(data);

		drawnRect = { std::min(drawnRect.left, rect.left), std::min(drawnRect.top, rect.top), std::max(drawnRect.right, rect.right), std::max(drawnRect.bottom, rect.bottom) };
		if (half)
			rect = { rect.left / 2, rect.top / 2, (rect.right + 1) / 2, (rect.bottom + 1) / 2 };
		context->RSSetScissorRects(1, &rect);

		if (detection.gpuSpikeLog > 0.0f)  // the label only when a probe can use it
			ProbeStamp(std::format("{:08X} {} {} cop{} {}x{} {:.0f} steps", m.fireId, kind.name, m.copies.size(), m.copies.size() == 1 ? "y" : "ies", rect.right - rect.left,
				rect.bottom - rect.top, data.P[6].y));
		ID3D11ShaderResourceView* srvs[3]{ depthSRV, kind.frames[frame].get(), kind.frames[next].get() };
		context->PSSetShaderResources(0, 3, srvs);
		// t8..t10: the optional channels (null when absent: the shader never samples them then)
		const uint32_t colourBase = count * (kind.hasAux ? 2u : 1u);
		ID3D11ShaderResourceView* extra[3]{ kind.hasAux ? kind.frames[count + frame].get() : nullptr, kind.hasColour ? kind.frames[colourBase + frame].get() : nullptr,
			kind.hasColour ? kind.frames[colourBase + next].get() : nullptr };
		context->PSSetShaderResources(8, 3, extra);
		context->Draw(3, 0);

		submitted.insert(m.fireId);
		drawnLastFrame++;
		anyDrawn = true;
	}

	// the half-resolution fires onto the scene: rgb added, the scene multiplied by the transmittance
	if (half && anyDrawn) {
		ID3D11RenderTargetView* mainRTV = main.RTV;
		context->OMSetRenderTargets(1, &mainRTV, nullptr);
		context->OMSetBlendState(blendState.get(), nullptr, 0xFFFFFFFF);
		D3D11_VIEWPORT fullView{ 0.0f, 0.0f, dyn.x, dyn.y, 0.0f, 1.0f };
		context->RSSetViewports(1, &fullView);
		// the marched area (a pixel or two wider: the upsample's taps), not the whole screen
		const D3D11_RECT around{ std::max(drawnRect.left - 2, 0L), std::max(drawnRect.top - 2, 0L),
			std::min(drawnRect.right + 2, static_cast<LONG>(dyn.x)), std::min(drawnRect.bottom + 2, static_cast<LONG>(dyn.y)) };
		context->RSSetScissorRects(1, &around);
		FireCB data{};
		data.Screen = { dyn.x, dyn.y, target.x, target.y };
		fireCB->Update(data);
		if (detection.gpuSpikeLog > 0.0f)  // the label only when a probe can use it
			ProbeStamp(std::format("composite {}x{}", around.right - around.left, around.bottom - around.top));
		context->PSSetShader(compositePS.get(), nullptr, 0);
		ID3D11ShaderResourceView* srvs[4]{ depthSRV, nullptr, nullptr, fireSRV.get() };
		context->PSSetShaderResources(0, 4, srvs);
		context->Draw(3, 0);
		ID3D11ShaderResourceView* none[4]{};
		context->PSSetShaderResources(0, 4, none);
		context->PSSetShader(firePS.get(), nullptr, 0);
	}
	D3D11_VIEWPORT full{ 0.0f, 0.0f, dyn.x, dyn.y, 0.0f, 1.0f };
	context->RSSetViewports(1, &full);
	{
		ID3D11RenderTargetView* mainRTV = main.RTV;
		context->OMSetRenderTargets(1, &mainRTV, nullptr);
		context->OMSetBlendState(blendState.get(), nullptr, 0xFFFFFFFF);
	}

	ProbeEnd();
	globals::profiler->EndPass();

	// the debug view ([Detection] DebugBoxes): every drawn volume's box outlined, seen through the scene - a volume that
	// moved or resized between two frames shows in a frame diff
	if (detection.debugBoxes) {
		ID3D11ShaderResourceView* depthOnly[3]{ depthSRV, nullptr, nullptr };
		context->PSSetShaderResources(0, 3, depthOnly);
		for (auto& d : draws) {
			const float c = std::cos(d.yaw), s = std::sin(d.yaw);
			FireCB data{};
			data.BoxCenter = { d.bottom.x - eye.x, d.bottom.y - eye.y, d.bottom.z - eye.z, c };
			data.BoxSize = { d.size.x, d.size.y, d.size.z, s };
			data.VolRes = { 1.0f, 1.0f, 1.0f, 1.0f };
			data.Screen = { dyn.x, dyn.y, 1.0f / dyn.x, 1.0f / dyn.y };
			data.P[8] = { 0.0f, 0.0f, 1.0f, 1.0f };
			data.P[11] = { 0.0f, 1.0f, 0.0f, 0.0f };  // y: full-resolution depth
			data.Misc = { 0.0f, 0.0f, 1.0f, 0.0f };   // z: outline mode
			D3D11_RECT rect{};
			if (!screenRect(data.BoxCenter, d.size, c, s, rect))
				continue;
			fireCB->Update(data);
			context->RSSetScissorRects(1, &rect);
			context->Draw(3, 0);
		}
		// a fuel anchor's fitted logs: small boxes along each axis, a larger one at its raised end, the largest at the core
		std::unordered_set<const Tracked*> marked;
		for (auto& d : draws) {
			if (!marked.insert(d.fire).second)
				continue;
			for (auto& [at, size] : d.fire->fuelMarks) {
				FireCB data{};
				data.BoxCenter = { at.x - eye.x, at.y - eye.y, at.z - 0.5f * size - eye.z, 1.0f };
				data.BoxSize = { size, size, size, 0.0f };
				data.VolRes = { 1.0f, 1.0f, 1.0f, 1.0f };
				data.Screen = { dyn.x, dyn.y, 1.0f / dyn.x, 1.0f / dyn.y };
				data.P[8] = { 0.0f, 0.0f, 1.0f, 1.0f };
				data.P[11] = { 0.0f, 1.0f, 0.0f, 0.0f };
				data.Misc = { 0.0f, 0.0f, 1.0f, 0.0f };
				D3D11_RECT rect{};
				if (!screenRect(data.BoxCenter, float3{ size, size, size }, 1.0f, 0.0f, rect))
					continue;
				fireCB->Update(data);
				context->RSSetScissorRects(1, &rect);
				context->Draw(3, 0);
			}
		}
	}

	ID3D11ShaderResourceView* nullSRVs[3]{};
	context->PSSetShaderResources(0, 3, nullSRVs);
	context->PSSetShaderResources(8, 3, nullSRVs);

	backup.Restore(context);
	backup.Release();
}

#undef I18N_KEY_PREFIX
