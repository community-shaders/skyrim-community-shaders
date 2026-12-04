#include "VolumetricFire.h"

#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <imgui.h>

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
	DarkShading)

namespace
{
	constexpr int kMaxFiresLimit = 32;
	constexpr uint32_t kScanInterval = 15;                              // frames between checks of the tracked fires
	constexpr std::chrono::microseconds kScanBudget{ 30 };              // the reference queue's time per frame
	constexpr float kStepVox[4] = { 2.0f, 1.25f, 0.9f, 0.6f };          // march step (voxels) per quality
	constexpr float kMaxSteps[4] = { 128.0f, 256.0f, 320.0f, 512.0f };  // enough for the box's diagonal at that step: the flame tops are never cut off
	constexpr float kMaxLod = 2.0f;                                     // the coarsest mip a far fire samples
	constexpr float kFlameFootprint = 0.7f;                             // fires closer than this share of the box width share one volume
	constexpr float kFlameShare = 0.45f;                                // the visible flames' share of the box height
	constexpr uint32_t kReleaseFrames = 600;                            // a kind no fire has wanted for this many frames (~10 s) is released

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

	float Get(const json& a_j, const char* a_key, float a_default)
	{
		auto it = a_j.find(a_key);
		return it != a_j.end() && it->is_number() ? it->get<float>() : a_default;
	}

	float3 Get3(const json& a_j, const char* a_key, float3 a_default)
	{
		auto it = a_j.find(a_key);
		if (it == a_j.end() || !it->is_array() || it->size() != 3)
			return a_default;
		return { (*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>() };
	}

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
	settings = o_json;
	settings.MaxFires = std::clamp(settings.MaxFires, 1, kMaxFiresLimit);
	settings.MaxSmallFires = std::clamp(settings.MaxSmallFires, 0, 64);
	settings.Quality = std::clamp(settings.Quality, 0, 3);
	settings.FlameOpacity = std::clamp(settings.FlameOpacity, 0.0f, 3.0f);
	settings.DarkShading = std::clamp(settings.DarkShading, 0.0f, 3.0f);
}

void VolumetricFire::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VolumetricFire::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable"), "Enable"), &settings.Enabled);
	ImGui::SliderFloat(T(TKEY("max_distance"), "Max Distance"), &settings.MaxDistance, 500.0f, 8000.0f, "%.0f units");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("max_distance_tip"), "Fires farther than this keep their mesh flames."));
	const char* qualities[] = { T(TKEY("quality_low"), "Low"), T(TKEY("quality_medium"), "Medium"), T(TKEY("quality_high"), "High"), T(TKEY("quality_ultra"), "Ultra") };
	ImGui::SliderInt(T(TKEY("quality"), "Quality"), &settings.Quality, 0, 3, qualities[std::clamp(settings.Quality, 0, 3)]);
	ImGui::SliderInt(T(TKEY("max_fires"), "Max Fires"), &settings.MaxFires, 1, kMaxFiresLimit);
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
	ImGui::Text(T(TKEY("groups"), "Fuel groups last frame: %d"), static_cast<int>(groupsLastFrame));
}

void VolumetricFire::SetupResources()
{
	if (REL::Module::IsVR()) {
		logger::info("[VolumetricFire] not available in VR yet (single-view pass): fires keep their mesh flames");
		return;
	}
	auto device = globals::d3d::device;

	fireCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<FireCB>(), "VolumetricFire::FireCB");

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxAnisotropy = 1;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, volumeSampler.put()));
	Util::SetResourceName(volumeSampler.get(), "VolumetricFire::VolumeSampler");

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
	LoadKinds();
}

void VolumetricFire::ClearShaderCache()
{
	fireVS = nullptr;
	firePS = nullptr;
	CompileShaders();
}

void VolumetricFire::CompileShaders()
{
	if (auto vs = reinterpret_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricFire\\VolumetricFire.hlsl", {}, "vs_5_0", "MainVS")))
		fireVS.attach(vs), Util::SetResourceName(vs, "VolumetricFire::VS");
	if (auto ps = reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricFire\\VolumetricFire.hlsl", {}, "ps_5_0", "MainPS")))
		firePS.attach(ps), Util::SetResourceName(ps, "VolumetricFire::PS");
}

void VolumetricFire::LoadKinds()
{
	kinds.clear();
	baseHasFlames.clear();
	LoadDetection();
	kindsLoaded = true;
	const std::filesystem::path root = "Data\\Shaders\\VolumetricFire";
	std::error_code ec;
	if (!std::filesystem::is_directory(root, ec)) {
		logger::warn("[VolumetricFire] {} not found: no fire kinds installed", root.string());
		return;
	}
	for (auto& dir : std::filesystem::directory_iterator(root, ec)) {
		if (!dir.is_directory())
			continue;
		const auto name = dir.path().filename().string();
		const auto jsonPath = dir.path() / (name + ".json");
		if (!std::filesystem::exists(jsonPath, ec))
			continue;
		try {
			std::ifstream f(jsonPath);
			json j = json::parse(f);
			Kind k;
			k.name = name;
			k.fps = Get(j, "fps", 60.0f);
			k.sizeUnits = Get3(j, "sizeUnits", k.sizeUnits);
			k.originUnits = Get3(j, "originUnits", k.originUnits);
			k.refFlameRadius = Get(j, "refFlameRadius", k.refFlameRadius);
			k.anchorDrop = Get(j, "anchorDrop", k.anchorDrop);
			k.line = j.value("line", false);
			k.isSmall = j.value("small", false);
			k.refFlameHeight = Get(j, "refFlameHeight", k.refFlameHeight);
			k.refWidth = Get(j, "refWidth", k.refWidth);
			k.flameBase = std::clamp(Get(j, "flameBase", k.flameBase), 0.0f, 0.9f);
			k.flameTop = Get(j, "flameTop", k.flameTop);
			if (k.flameTop <= k.flameBase + 0.05f)
				k.flameTop = (k.line ? 0.5f : kFlameShare);
			k.flameTop = std::min(k.flameTop, 1.0f);
			k.resolution = Get3(j, "resolution", k.resolution);
			k.flamePeak = Get(j, "flamePeak", 1.0f);
			k.densityPeak = Get(j, "densityPeak", 1.0f);
			k.voxelCm = Get(j, "voxelCm", 1.0f);
			const json look = j.value("look", json::object());
			for (auto& g : look.value("Gradient", json::array())) {
				if (g.size() == 4 && k.gradient.size() < 16)
					k.gradient.push_back({ g[0].get<float>(), SrgbToLinear(g[1].get<float>()), SrgbToLinear(g[2].get<float>()), SrgbToLinear(g[3].get<float>()) });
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
			if (k.gradient.size() < 2)
				k.gradient = { { 0.0f, 0.06f, 0.01f, 0.0f }, { 1.0f, 1.0f, 0.45f, 0.1f } };

			if (const int format = j.value("format", 1); format != 2) {
				logger::warn("[VolumetricFire] {}: data format {} is not supported (2 = BC1 frames, blended): update the fire data", name, format);
				continue;
			}
			k.dir = dir.path();
			k.frameCount = j.value("frames", 0);
			if (k.frameCount <= 0 || !std::filesystem::exists(k.dir / "frame_000.dds", ec)) {
				logger::warn("[VolumetricFire] {}: no frames, skipped", name);
				continue;
			}
			logger::info("[VolumetricFire] kind {}: {} frames at {} fps, loaded while a fire of this kind is in range; flames {:.2f}..{:.2f} of the box height", name, k.frameCount, k.fps, k.flameBase, k.flameTop);
			kinds.push_back(std::move(k));
		} catch (const std::exception& e) {
			logger::error("[VolumetricFire] {}: {}", jsonPath.string(), e.what());
		}
	}
	logger::info("[VolumetricFire] {} kind(s) installed", kinds.size());
}

namespace
{
	// a kind's frames, read and created on a worker thread (the device is free-threaded); empty = a frame failed
	VolumetricFire::Kind::Frames LoadFrames(std::filesystem::path a_dir, int a_count, std::string a_name)
	{
		VolumetricFire::Kind::Frames frames;
		frames.reserve(a_count);
		for (int i = 0; i < a_count; i++) {
			auto srv = LoadVolume(a_dir / std::format("frame_{:03d}.dds", i));
			if (!srv) {
				logger::warn("[VolumetricFire] {}: frame {} missing or not a 3D texture", a_name, i);
				return {};
			}
			Util::SetResourceName(srv.get(), "VolumetricFire::%s frame %d", a_name.c_str(), i);
			frames.push_back(std::move(srv));
		}
		return frames;
	}
}

bool VolumetricFire::KindReady(uint32_t a_kind)
{
	if (a_kind >= kinds.size())
		return false;
	auto& k = kinds[a_kind];
	k.lastWanted = frameIndex;
	if (!k.frames.empty())
		return true;
	if (!k.pending.valid()) {
		if (!k.failed)
			k.pending = std::async(std::launch::async, LoadFrames, k.dir, k.frameCount, k.name);
		return false;
	}
	if (k.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		return false;
	k.frames = k.pending.get();
	if (k.frames.empty()) {
		k.failed = true;
		return false;
	}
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
	return true;
}

// a kind no fire has wanted for kReleaseFrames (every kind when a_idleOnly is false) gives its video memory back
void VolumetricFire::ReleaseKinds(bool a_idleOnly)
{
	for (auto& k : kinds) {
		if (a_idleOnly && frameIndex - k.lastWanted < kReleaseFrames)
			continue;
		if (k.pending.valid() && k.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
			k.pending.get();  // a finished load nobody wants any more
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
	if (auto v = SplitList(ini.GetValue("Fuel", "FuelNames", nullptr)); !v.empty())
		detection.fuelNames = v;
	if (auto v = SplitList(ini.GetValue("Fuel", "CoalNames", nullptr)); !v.empty())
		detection.coalNames = v;
	if (auto v = SplitList(ini.GetValue("Fuel", "Exclude", nullptr)); !v.empty())
		detection.fuelExclude = v;
	detection.fuelProbe = ini.GetBoolValue("Fuel", "Probe", detection.fuelProbe);
	detection.fuelBoxes = ini.GetBoolValue("Fuel", "DebugBoxes", detection.fuelBoxes);
	detection.heightCap = static_cast<float>(ini.GetDoubleValue("Fuel", "HeightCap", detection.heightCap));
	detection.widthCap = static_cast<float>(ini.GetDoubleValue("Fuel", "WidthCap", detection.widthCap));
	detection.flameVisible = std::clamp(static_cast<float>(ini.GetDoubleValue("Fuel", "FlameVisible", detection.flameVisible)), 0.1f, 1.0f);
	detection.neighbourReach = static_cast<float>(ini.GetDoubleValue("Fuel", "NeighbourReach", detection.neighbourReach));
	detection.mergeGap = static_cast<float>(ini.GetDoubleValue("Fuel", "MergeGap", detection.mergeGap));
	detection.mergeTop = static_cast<float>(ini.GetDoubleValue("Fuel", "MergeTop", detection.mergeTop));
	CSimpleIniA::TNamesDepend keys;
	if (ini.GetAllKeys("Overrides", keys)) {
		for (auto& k : keys) {
			auto values = SplitList(ini.GetValue("Overrides", k.pItem, ""));
			float2 gs{ 1.0f, 1.0f };
			if (values.size() > 0)
				gs.x = std::stof(values[0]);
			if (values.size() > 1)
				gs.y = std::stof(values[1]);
			detection.overrides.emplace_back(Lower(k.pItem), gs);
		}
	}
	logger::info("[VolumetricFire] Detection.ini: {} flame texture patterns, {} ignore patterns, {} overrides, scroller rule {}",
		detection.flameTextures.size(), detection.ignore.size(), detection.overrides.size(), detection.scrollerRule);
	logger::info("[VolumetricFire] fuel probe {}, debug boxes {}, height cap {:.2f}, flame visible {:.2f}, reach {:.0f}, merge gap {:.0f} top {:.0f}; wood names [{}], coal names [{}]",
		detection.fuelProbe, detection.fuelBoxes, detection.heightCap, detection.flameVisible, detection.neighbourReach, detection.mergeGap, detection.mergeTop,
		JoinList(detection.fuelNames), JoinList(detection.coalNames));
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
	std::string effects;  // every effect shape and what was decided for it (logged once per model)
	RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_geom) {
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
		return RE::BSVisit::BSVisitControl::kContinue;
	});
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

void VolumetricFire::SetCardsHidden(Tracked& a_fire, bool a_hidden)
{
	if (a_fire.hidden == a_hidden)
		return;
	if (!Alive(a_fire)) {
		// its 3D is gone (cell unloaded) or replaced: the old cards may already be freed - never touch them
		a_fire.hidden = false;
		return;
	}
	for (auto& card : a_fire.cards) {
		if (card)
			card->SetAppCulled(a_hidden);
	}
	for (auto& extra : a_fire.extraFlames) {
		if (extra)
			extra->SetAppCulled(a_hidden);
	}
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
	drawLogged.clear();
	groupLogged.clear();
	groupLineCount.clear();
	scanCountdown = 0;
	work.clear();
	retry.clear();
	noRootTries.clear();
	lastCell = nullptr;
	needSweep = true;
}

// a reference whose 3D loaded or unloaded: checked on the render thread, a slice per frame
RE::BSEventNotifyControl VolumetricFire::LoadSink::ProcessEvent(const RE::TESObjectLoadedEvent* a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*)
{
	if (a_event && owner && owner->listening) {
		std::lock_guard lock(owner->incomingLock);
		owner->incoming.push_back(a_event->formID);
	}
	return RE::BSEventNotifyControl::kContinue;
}

void VolumetricFire::DataLoaded()
{
	if (REL::Module::IsVR())
		return;
	loadSink.owner = this;
	if (auto events = RE::ScriptEventSourceHolder::GetSingleton())
		events->AddEventSink<RE::TESObjectLoadedEvent>(&loadSink);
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
	auto drop = [&]() {
		if (existing != tracked.end()) {
			SetCardsHidden(existing->second, false);
			tracked.erase(existing);
		}
		return true;
	};
	auto a_ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_id);
	if (Gone(a_ref) || a_ref->Is(RE::FormType::ActorCharacter))
		return drop();
	auto base = a_ref->GetBaseObject();
	auto root = a_ref->Get3D();
	if (base && !root && existing == tracked.end() && a_ref->GetParentCell() && a_ref->GetParentCell()->IsAttached()) {
		// its load event came before its 3D was attached (seen on AE 1.6.1170): looked at again a few times, then left
		auto& tries = noRootTries[a_id];
		if (tries < 6) {
			tries++;
			retry.emplace_back(a_id, frameIndex + kScanInterval * tries);
		}
		return true;
	}
	if (!base || !root)
		return drop();
	noRootTries.erase(a_id);
	auto known = baseHasFlames.find(base->GetFormID());
	if (known != baseHasFlames.end() && !known->second)
		return drop();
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
		baseHasFlames[base->GetFormID()] = FindCards(root, probe, found);
		if (probe.cards.empty())
			return drop();
	}

	auto& fire = tracked[a_id];
	if (fire.root == root)
		return true;
	SetCardsHidden(fire, false);
	fire.cards.clear();
	fire.extraFlames.clear();
	fire.tooSmall = false;
	fire.ref = a_ref->GetHandle();
	fire.root = root;
	fire.kind = 0;
	fire.fuel = {};
	fire.fuel.nextFrame = frameIndex + 2;  // placed and bounded first
	fire.phase = static_cast<float>((a_id * 2654435761u) % 10007u) / 10007.0f * 60.0f;
	std::string found;
	FindCards(root, fire, found);
	const auto fp = Measure(fire.cards, detection.tileRatio, detection.maxTiles);
	if (fire.cards.empty()) {
		tracked.erase(a_id);
		return true;
	}
	if (fp.hi.z - fp.lo.z < 2.0f || fp.hi.x - fp.lo.x < 2.0f) {
		// the 3D is attached but not placed yet (bounds still empty): sizing it now would mis-classify it - try again
		tracked.erase(a_id);
		retry.emplace_back(a_id, frameIndex + kScanInterval);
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
		if (kinds[k].isSmall == fire.tooSmall && (kinds[k].isSmall || kinds[k].line == hearth)) {
			fire.kind = k;
			kindFound = true;
			break;
		}
	}
	if (!kindFound && fire.tooSmall)
		fire.kind = UINT32_MAX;  // no small kind installed: keeps its cards
	if (logged.insert(a_id).second) {
		logger::info("[VolumetricFire] fire {:08X} base {:08X} '{}' model '{}': {} card(s) [{}]; bounds {:.0f} x {:.0f} x {:.0f} at ({:.0f}, {:.0f}, {:.0f}); tiles {}; gain {:.2f}; speed {:.2f}; other flame shapes hidden with them {}; bed {}{}; {}",
			a_id, base->GetFormID(), base->GetName(), modelPath, fire.cards.size(), found,
			fp.hi.x - fp.lo.x, fp.hi.y - fp.lo.y, fp.height, (fp.lo.x + fp.hi.x) * 0.5f, (fp.lo.y + fp.hi.y) * 0.5f, fp.lo.z, fp.tiles, fire.gain, fire.speed, fire.extraFlames.size(), fire.bed.size(), fire.particleCards ? ", particle flames" : "",
			fire.kind >= kinds.size() ? std::string("torch-sized, no small kind - keeps its cards") : "drawn as " + kinds[fire.kind].name);
	}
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
		} else {
			++it;
		}
	}
	std::erase_if(retry, [&](const auto& a_entry) {
		if (static_cast<int32_t>(frameIndex - a_entry.second) < 0)
			return false;
		work.push_back(a_entry.first);
		return true;
	});
}

// the queue worked off within a time budget per frame
void VolumetricFire::ScanFires()
{
	{
		std::lock_guard lock(incomingLock);
		work.insert(work.end(), incoming.begin(), incoming.end());
		incoming.clear();
	}
	if (auto player = RE::PlayerCharacter::GetSingleton()) {
		auto cell = player->GetParentCell();
		const bool wasInterior = lastCell && lastCell->IsInteriorCell();
		if (cell && cell != lastCell && (cell->IsInteriorCell() || wasInterior || !lastCell))
			needSweep = true;  // a door or a coc: every loaded reference looked at once more (cheap - bases are cached)
		if (cell)
			lastCell = cell;
	}
	if (work.empty() && ++idleSweepFrames > 600)  // about every 5-10 s while nothing is queued; bases are cached, so cheap
		needSweep = true;
	if (needSweep) {
		Sweep();
		idleSweepFrames = 0;
	}
	if (scanCountdown == 0) {
		CheckTracked();
		scanCountdown = kScanInterval;
	}
	scanCountdown--;
	if (work.empty())
		return;

	const auto start = std::chrono::steady_clock::now();
	int newBases = 0;
	int done = 0;
	while (!work.empty()) {
		if (!Classify(work.front(), newBases))
			break;
		work.pop_front();
		if ((++done & 7) == 0 && std::chrono::steady_clock::now() - start > kScanBudget)
			break;
	}
}

////////////////////////////////////////////////////////////////////////////////////
// The fuel probe (design: 4. plans\volumetric-fire-mesh-anchored-design.md, build step 1): log-only. For each fire, the
// wood / coal it burns on - in its own 3D first, then in a neighbour's, then coal, then the flame's foot - read from the
// loaded geometry (the CPU vertex copy where the game keeps one, the shapes' bounds otherwise), fires on the same fuel
// grouped, and the volume the 2026-12-02 decisions call for computed (outlined when [Fuel] DebugBoxes is on). Build step 2:
// every fire with fuel is drawn as part of its group (BuildGroups, DrawFires); fires with no fuel keep the per-fire path.

namespace
{
	// a shape's model-space positions out of a CPU vertex copy; SEH-guarded (no C++ objects in this frame): a stale or
	// odd buffer gives up instead of faulting
	bool CopyPositions(const std::uint8_t* a_data, std::uint32_t a_count, std::uint32_t a_stride, bool a_full, float* a_out)
	{
		__try {
			for (std::uint32_t i = 0; i < a_count; i++) {
				const std::uint8_t* v = a_data + static_cast<size_t>(i) * a_stride;
				if (a_full) {
					const float* f = reinterpret_cast<const float*>(v);
					a_out[i * 3 + 0] = f[0];
					a_out[i * 3 + 1] = f[1];
					a_out[i * 3 + 2] = f[2];
				} else {
					const auto* h = reinterpret_cast<const std::uint16_t*>(v);
					a_out[i * 3 + 0] = DirectX::PackedVector::XMConvertHalfToFloat(h[0]);
					a_out[i * 3 + 1] = DirectX::PackedVector::XMConvertHalfToFloat(h[1]);
					a_out[i * 3 + 2] = DirectX::PackedVector::XMConvertHalfToFloat(h[2]);
				}
			}
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	// one shape in world space: its box and its vertex heights (from the vertices when the game keeps a CPU copy)
	struct ShapeRead
	{
		RE::NiPoint3 lo{ FLT_MAX, FLT_MAX, FLT_MAX }, hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
		std::vector<float> zs;
		std::uint32_t verts = 0;      // the shape's vertex count (its runtime data)
		const char* source = "none";  // raw / dynamic / bound
		bool rawPresent = false;      // rendererData->rawVertexData not null
		bool skinned = false;
		std::uint32_t stride = 0;  // the decode: vertex size (bytes) and precision
		bool full = false;
		std::uint32_t rejected = 0;  // decoded vertices outside the shape's own model bound (a wrong decode shows here)
	};

	void Grow(RE::NiPoint3& a_lo, RE::NiPoint3& a_hi, const RE::NiPoint3& a_p)
	{
		a_lo = { std::min(a_lo.x, a_p.x), std::min(a_lo.y, a_p.y), std::min(a_lo.z, a_p.z) };
		a_hi = { std::max(a_hi.x, a_p.x), std::max(a_hi.y, a_p.y), std::max(a_hi.z, a_p.z) };
	}

	bool ReadShape(RE::BSGeometry* a_geom, ShapeRead& a_out)
	{
		if (!a_geom)
			return false;
		const auto& world = a_geom->world;
		auto& geo = a_geom->GetGeometryRuntimeData();
		a_out.skinned = geo.skinInstance != nullptr;
		std::uint32_t count = 0;
		if (auto tri = a_geom->AsTriShape())
			count = tri->GetTrishapeRuntimeData().vertexCount;
		a_out.verts = count;
		std::vector<float> pos;
		if (auto dyn = netimmerse_cast<RE::BSDynamicTriShape*>(a_geom); dyn && count) {
			auto& dd = dyn->GetDynamicTrishapeRuntimeData();
			if (dd.dynamicData && dd.dataSize >= count * 16u) {
				pos.resize(static_cast<size_t>(count) * 3);
				if (CopyPositions(static_cast<const std::uint8_t*>(dd.dynamicData), count, 16, true, pos.data()))
					a_out.source = "dynamic";
				else
					pos.clear();
			}
		}
		if (pos.empty() && geo.rendererData) {
			a_out.rawPresent = geo.rendererData->rawVertexData != nullptr;
			const auto desc = geo.rendererData->vertexDesc;
			std::uint64_t descBits = 0;
			std::memcpy(&descBits, &desc, sizeof(descBits));  // the low nibble: the vertex size / 4
			const std::uint32_t stride = static_cast<std::uint32_t>(descBits & 0xF) * 4;
			const bool full = desc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC);
			a_out.stride = stride;
			a_out.full = full;
			if (a_out.rawPresent && count && count < 65536 && stride >= 6u && !a_out.skinned) {
				// the declared precision first; when most of its vertices fall outside the model bound, the other one
				// (AE 1.6.1170, 2026-12-03: every vanilla fire shape declared half at stride 32 and decoded as garbage)
				const auto& mb = a_geom->GetModelData().modelBound;
				const float limit = mb.radius > 0.0f ? mb.radius * 1.05f + 1.0f : FLT_MAX;
				auto outside = [&](const std::vector<float>& a_pos) {
					std::uint32_t n = 0;
					for (size_t i = 0; i + 2 < a_pos.size(); i += 3) {
						const RE::NiPoint3 local{ a_pos[i], a_pos[i + 1], a_pos[i + 2] };
						if (!std::isfinite(local.x) || !std::isfinite(local.y) || !std::isfinite(local.z) || local.GetDistance(mb.center) > limit)
							n++;
					}
					return n;
				};
				pos.resize(static_cast<size_t>(count) * 3);
				if (CopyPositions(geo.rendererData->rawVertexData, count, stride, full, pos.data())) {
					a_out.source = "raw";
					const std::uint32_t out = outside(pos);
					if (out * 10 > count && stride >= (full ? 6u : 12u)) {
						std::vector<float> other(pos.size());
						if (CopyPositions(geo.rendererData->rawVertexData, count, stride, !full, other.data()) && outside(other) < out) {
							pos.swap(other);
							a_out.full = !full;
							a_out.source = full ? "raw (as half)" : "raw (as full)";
						}
					}
				} else {
					pos.clear();
				}
			}
		}
		if (!pos.empty()) {
			// every decoded vertex must lie inside the shape's own model bound (local space): a wrong decode is caught
			// here instead of turning into a box the size of the world
			const auto& mb = a_geom->GetModelData().modelBound;
			const float limit = mb.radius > 0.0f ? mb.radius * 1.05f + 1.0f : FLT_MAX;
			a_out.zs.reserve(pos.size() / 3);
			RE::NiPoint3 lo{ FLT_MAX, FLT_MAX, FLT_MAX }, hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
			for (size_t i = 0; i + 2 < pos.size(); i += 3) {
				const RE::NiPoint3 local{ pos[i], pos[i + 1], pos[i + 2] };
				if (!std::isfinite(local.x) || !std::isfinite(local.y) || !std::isfinite(local.z) || local.GetDistance(mb.center) > limit) {
					a_out.rejected++;
					continue;
				}
				const RE::NiPoint3 p = world * local;
				Grow(lo, hi, p);
				a_out.zs.push_back(p.z);
			}
			const size_t total = pos.size() / 3;
			if (!a_out.zs.empty() && a_out.rejected * 10 <= total) {  // at most 10 % outside: the decode is right
				a_out.lo = lo;
				a_out.hi = hi;
				return true;
			}
			a_out.zs.clear();
			a_out.source = "raw-bad";  // logged as such; the bound below is used
		}
		// the fallback: the shape's own world bound (a sphere, but per shape)
		const auto& b = a_geom->worldBound;
		if (b.radius <= 0.0f)
			return false;
		if (std::string_view(a_out.source) != "raw-bad")
			a_out.source = "bound";
		Grow(a_out.lo, a_out.hi, b.center - RE::NiPoint3{ b.radius, b.radius, b.radius });
		Grow(a_out.lo, a_out.hi, b.center + RE::NiPoint3{ b.radius, b.radius, b.radius });
		a_out.zs.push_back(b.center.z);
		return true;
	}

	float Percentile(std::vector<float> a_values, float a_p)
	{
		if (a_values.empty())
			return 0.0f;
		const size_t k = std::min(a_values.size() - 1, static_cast<size_t>(a_p * static_cast<float>(a_values.size() - 1) + 0.5f));
		std::nth_element(a_values.begin(), a_values.begin() + k, a_values.end());
		return a_values[k];
	}

	// the fuel shapes of one 3D, of one tier (1 wood, 2 coal), merged
	struct FuelScan
	{
		RE::NiPoint3 lo{ FLT_MAX, FLT_MAX, FLT_MAX }, hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
		std::vector<float> zs;
		std::string shapes;  // name(source, vertices, raw yes/no)
		int raw = 0, noRaw = 0, bound = 0, dynamic = 0, tooBig = 0, rawBad = 0;
		std::uint32_t verts = 0;
		bool any = false;
		RE::NiPoint3 Centre() const { return (lo + hi) * 0.5f; }
	};

	constexpr float kFuelShapeMaxRadius = 400.0f;  // a "wood" shape bigger than this is a building, not a fire's fuel

	int FuelTier(RE::BSGeometry* a_geom, const VolumetricFire::Detection& a_d)
	{
		if (!a_geom || netimmerse_cast<RE::NiParticleSystem*>(a_geom))
			return 0;
		// vanilla's burning log (C_log02) is an effect-shader shape: wood by name, whatever the shader (the fire's own flame
		// cards are skipped by the caller). A merged shape carries every source name, "BurningWood:1 - L1_RocksBottomLog:1"
		// (campfire01burning): each part is judged on its own, so a rock part does not hide the wood beside it
		const std::string n = Lower(a_geom->name.c_str());
		int best = 0;
		size_t start = 0;
		while (start <= n.size()) {
			size_t end = n.find(" - ", start);
			if (end == std::string::npos)
				end = n.size();
			const std::string part = n.substr(start, end - start);
			if (!part.empty() && !ContainsAny(part, a_d.fuelExclude)) {
				if (ContainsAny(part, a_d.fuelNames))
					return 1;
				if (ContainsAny(part, a_d.coalNames))
					best = 2;
			}
			start = end + 3;
		}
		return best;
	}

	void ScanFuel(RE::NiAVObject* a_root, int a_tier, const VolumetricFire::Detection& a_d, FuelScan& a_out, const std::vector<RE::NiAVObject*>* a_skip = nullptr)
	{
		if (!a_root)
			return;
		RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_geom) {
			if (!a_geom || FuelTier(a_geom, a_d) != a_tier)
				return RE::BSVisit::BSVisitControl::kContinue;
			if (a_skip && std::find(a_skip->begin(), a_skip->end(), a_geom) != a_skip->end())
				return RE::BSVisit::BSVisitControl::kContinue;  // one of the fire's own flame cards
			if (a_geom->worldBound.radius > kFuelShapeMaxRadius) {
				a_out.tooBig++;
				return RE::BSVisit::BSVisitControl::kContinue;
			}
			ShapeRead s;
			if (!ReadShape(a_geom, s))
				return RE::BSVisit::BSVisitControl::kContinue;
			Grow(a_out.lo, a_out.hi, s.lo);
			Grow(a_out.lo, a_out.hi, s.hi);
			a_out.zs.insert(a_out.zs.end(), s.zs.begin(), s.zs.end());
			a_out.verts += s.verts;
			const std::string_view src = s.source;
			(src.starts_with("raw") && src != "raw-bad" ? a_out.raw : src == "dynamic" ? a_out.dynamic :
																						 a_out.bound)++;
			if (src == "raw-bad")
				a_out.rawBad++;
			if (!s.rawPresent)
				a_out.noRaw++;
			if (a_out.shapes.size() < 300) {
				const auto& wb = a_geom->worldBound;
				a_out.shapes += std::format("{}'{}' {} {}v (stride {}{}, {} outside bound) raw {} box {:.0f}x{:.0f}x{:.0f} vs sphere r {:.0f}{}", a_out.shapes.empty() ? "" : ", ", a_geom->name.c_str(), s.source, s.verts,
					s.stride, s.full ? " full" : " half", s.rejected, s.rawPresent ? "yes" : "no", s.hi.x - s.lo.x, s.hi.y - s.lo.y, s.hi.z - s.lo.z, wb.radius, s.skinned ? " skinned" : "");
			}
			a_out.any = true;
			return RE::BSVisit::BSVisitControl::kContinue;
		});
	}

	const char* HowName(VolumetricFire::Tracked::Fuel::How a_how)
	{
		using How = VolumetricFire::Tracked::Fuel::How;
		switch (a_how) {
		case How::kOwnWood:
			return "own wood";
		case How::kNeighbourWood:
			return "neighbour wood";
		case How::kOwnCoal:
			return "own coal";
		case How::kNeighbourCoal:
			return "neighbour coal";
		case How::kFoot:
			return "no fuel: flame foot";
		case How::kSmall:
			return "torch-sized: flame foot";
		default:
			return "none";
		}
	}
}

void VolumetricFire::ProbeFuel(RE::FormID a_id, Tracked& a_fire)
{
	using How = Tracked::Fuel::How;
	auto& fuel = a_fire.fuel;
	if (!Alive(a_fire)) {
		fuel.nextFrame = frameIndex + kScanInterval;
		return;
	}
	auto ref = a_fire.ref.get();
	auto base = ref ? ref->GetBaseObject() : nullptr;
	if (!ref || !base) {
		fuel.done = true;
		return;
	}
	fuel.tries++;

	// the flame cards' own world box: the flame's base (x, y) and its top / foot
	RE::NiPoint3 flo{ FLT_MAX, FLT_MAX, FLT_MAX }, fhi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
	int cardsRaw = 0, cardsBound = 0;
	for (auto* card : a_fire.cards) {
		auto geom = card ? card->AsGeometry() : nullptr;
		ShapeRead s;
		if (!geom || !ReadShape(geom, s))
			continue;
		Grow(flo, fhi, s.lo);
		Grow(flo, fhi, s.hi);
		(std::string_view(s.source).starts_with("raw") && std::string_view(s.source) != "raw-bad" ? cardsRaw : cardsBound)++;
	}
	if (flo.x > fhi.x) {
		logger::warn("[VolumetricFire] fuel {:08X}: no readable flame card - probe skipped", a_id);
		fuel.done = true;
		return;
	}
	fuel.flameLo = flo;
	fuel.flameHi = fhi;
	fuel.flameTop = fhi.z;
	fuel.flameFoot = flo.z;
	const RE::NiPoint3 flameBase{ 0.5f * (flo.x + fhi.x), 0.5f * (flo.y + fhi.y), flo.z };

	if (fuel.tries == 1 && detection.fuelProbe) {
		// every shape of the fire's own 3D, as the probe sees it: name, kind, shader, CPU vertex copy, vertices, decode
		std::string all;
		RE::BSVisit::TraverseScenegraphGeometries(a_fire.root, [&](RE::BSGeometry* a_geom) {
			if (!a_geom || all.size() > 1500)
				return RE::BSVisit::BSVisitControl::kContinue;
			auto prop = a_geom->GetGeometryRuntimeData().shaderProperty.get();
			const bool effect = prop && netimmerse_cast<RE::BSEffectShaderProperty*>(prop);
			const bool card = std::find(a_fire.cards.begin(), a_fire.cards.end(), a_geom) != a_fire.cards.end();
			ShapeRead s;
			ReadShape(a_geom, s);
			const int tier = FuelTier(a_geom, detection);
			all += std::format("{}'{}' {}{}{} {} {}v {} (stride {}{}, {} out) z {:.0f}..{:.0f}", all.empty() ? "" : " | ", a_geom->name.c_str(),
				netimmerse_cast<RE::NiParticleSystem*>(a_geom) ? "particles" : a_geom->AsTriShape() ? "tri" :
																									  "geom",
				effect ? "/effect" : "/lit",
				card ? "/CARD" : tier == 1 ? "/WOOD" :
							 tier == 2     ? "/COAL" :
											 "",
				s.rawPresent ? "raw" : "no-raw", s.verts, s.source, s.stride, s.full ? " full" : " half", s.rejected,
				s.lo.z, s.hi.z);
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		logger::info("[VolumetricFire] shapes {:08X}: {}", a_id, all);
	}

	FuelScan chosen;
	RE::FormID chosenRef = 0;
	How how = How::kFoot;
	int walked = 0, inRange = 0;
	if (a_fire.tooSmall) {
		how = How::kSmall;
	} else {
		FuelScan ownWood, ownCoal;
		ScanFuel(a_fire.root, 1, detection, ownWood, &a_fire.cards);
		ScanFuel(a_fire.root, 2, detection, ownCoal, &a_fire.cards);
		FuelScan nbWood, nbCoal;
		RE::FormID nbWoodRef = 0, nbCoalRef = 0;
		float nbWoodDist = FLT_MAX, nbCoalDist = FLT_MAX;
		if (!ownWood.any) {
			// a neighbour's fuel under the flame's base: plain distance (the pit's pieces have no links), once per probe
			auto tes = RE::TES::GetSingleton();
			const float reach = std::max(detection.neighbourReach, 0.5f * std::max(fhi.x - flo.x, fhi.y - flo.y));
			auto consider = [&](RE::TESObjectREFR* a_other) {
				if (!a_other || a_other == ref.get() || Gone(a_other) || a_other->Is(RE::FormType::ActorCharacter))
					return;
				// our own distance test (the interior range walk handed back the whole cell on AE)
				const auto op = a_other->GetPosition();
				if ((op.x - flameBase.x) * (op.x - flameBase.x) + (op.y - flameBase.y) * (op.y - flameBase.y) > (reach + 64.0f) * (reach + 64.0f))
					return;
				auto otherRoot = a_other->Get3D();
				auto otherBase = a_other->GetBaseObject();
				if (!otherRoot || !otherBase)
					return;
				inRange++;
				auto known = baseFuel.find(otherBase->GetFormID());
				if (known != baseFuel.end() && known->second == 0)
					return;
				if (walked >= 24)
					return;
				walked++;
				FuelScan w, c;
				ScanFuel(otherRoot, 1, detection, w);
				ScanFuel(otherRoot, 2, detection, c);
				if (known == baseFuel.end()) {
					auto model = otherBase->As<RE::TESModel>();
					const std::string path = model && model->GetModel() ? Lower(model->GetModel()) : std::string{};
					baseFuel[otherBase->GetFormID()] = ContainsAny(path, detection.ignore) ? 0 : static_cast<uint8_t>((w.any ? 1 : 0) | (c.any ? 2 : 0));
					if (ContainsAny(path, detection.ignore))
						return;
				}
				// the flame's base must lie over the fuel's footprint (with a margin), and the fuel near its height
				auto under = [&](const FuelScan& f, float& a_dist) {
					if (!f.any)
						return false;
					const float margin = std::max(8.0f, 0.15f * std::max(f.hi.x - f.lo.x, f.hi.y - f.lo.y));
					if (flameBase.x < f.lo.x - margin || flameBase.x > f.hi.x + margin || flameBase.y < f.lo.y - margin || flameBase.y > f.hi.y + margin)
						return false;
					if (f.lo.z > flameBase.z + 64.0f || f.hi.z < flameBase.z - 96.0f)
						return false;
					const auto c2 = f.Centre();
					a_dist = std::sqrt((c2.x - flameBase.x) * (c2.x - flameBase.x) + (c2.y - flameBase.y) * (c2.y - flameBase.y));
					return true;
				};
				float d = 0.0f;
				if (under(w, d) && d < nbWoodDist) {
					nbWoodDist = d;
					nbWood = std::move(w);
					nbWoodRef = a_other->GetFormID();
				}
				if (under(c, d) && d < nbCoalDist) {
					nbCoalDist = d;
					nbCoal = std::move(c);
					nbCoalRef = a_other->GetFormID();
				}
			};
			if (tes) {
				tes->ForEachReferenceInRange(ref.get(), reach + 64.0f, [&](RE::TESObjectREFR* a_other) {
					consider(a_other);
					return RE::BSContainer::ForEachResult::kContinue;
				});
			} else {
				logger::warn("[VolumetricFire] fuel {:08X}: no TES singleton - neighbour search skipped", a_id);
			}
		}
		if (ownWood.any) {
			how = How::kOwnWood, chosen = std::move(ownWood), chosenRef = a_id;
		} else if (nbWood.any) {
			how = How::kNeighbourWood, chosen = std::move(nbWood), chosenRef = nbWoodRef;
		} else if (ownCoal.any) {
			how = How::kOwnCoal, chosen = std::move(ownCoal), chosenRef = a_id;
		} else if (nbCoal.any) {
			how = How::kNeighbourCoal, chosen = std::move(nbCoal), chosenRef = nbCoalRef;
		}
	}

	fuel.how = how;
	fuel.fuelRef = chosen.any ? chosenRef : 0;
	if (chosen.any) {
		fuel.lo = chosen.lo;
		fuel.hi = chosen.hi;
		fuel.topZ = Percentile(chosen.zs, 0.8f);
	} else {
		fuel.lo = { flo.x, flo.y, flo.z };
		fuel.hi = { fhi.x, fhi.y, flo.z };
		fuel.topZ = flo.z;
	}
	// a fire that found no wood may be waiting for a neighbour's 3D: looked at again twice, about 2 s apart
	const bool again = !a_fire.tooSmall && how != How::kOwnWood && how != How::kNeighbourWood && fuel.tries < 3;
	fuel.done = !again;
	if (again)
		fuel.nextFrame = frameIndex + 120;

	logger::info("[VolumetricFire] fuel {:08X} base {:08X} '{}': {}{}; footprint {:.0f} x {:.0f} at ({:.0f}, {:.0f}), z {:.0f}..{:.0f}, top z {:.0f} (80th pct of {} heights); vertex source raw {} / dynamic {} / bound {} shape(s) ({} raw decode rejected), rawVertexData null on {}{}; flame box {:.0f} x {:.0f}, foot z {:.0f}, top z {:.0f} (cards: {} vertex, {} bound); neighbours in range {}, walked {}; try {}{}{}{}",
		a_id, base->GetFormID(), base->GetName(), HowName(how), chosen.any ? std::format(" from {:08X}", chosenRef) : std::string{},
		fuel.hi.x - fuel.lo.x, fuel.hi.y - fuel.lo.y, 0.5f * (fuel.lo.x + fuel.hi.x), 0.5f * (fuel.lo.y + fuel.hi.y), fuel.lo.z, fuel.hi.z, fuel.topZ, chosen.zs.size(),
		chosen.raw, chosen.dynamic, chosen.bound, chosen.rawBad, chosen.noRaw, chosen.tooBig ? std::format(", {} too big", chosen.tooBig) : std::string{},
		fhi.x - flo.x, fhi.y - flo.y, flo.z, fhi.z, cardsRaw, cardsBound, inRange, walked, fuel.tries, again ? " (again later)" : "",
		chosen.shapes.empty() ? "" : "; shapes: ", chosen.shapes);
}

namespace
{
	constexpr uint8_t kFlameSamples = 8;           // particle flames: height samples after the probe, 15 frames apart (~2 s)
	constexpr uint32_t kFlameSampleInterval = 15;  // frames between two samples
}

// each fire's fuel, found once (a few walks per frame); a particle-flame fire's height is then sampled for about two seconds
// (its particles may not have flown yet at the probe) and the highest kept - after that nothing about the fire is measured
// again, so its volume cannot move from frame to frame
void VolumetricFire::ProbeAll(const RE::NiPoint3& a_eye)
{
	int probes = 0;
	for (auto& [id, fire] : tracked) {
		auto& fuel = fire.fuel;
		if (static_cast<int32_t>(frameIndex - fuel.nextFrame) < 0)
			continue;
		if (fuel.done) {
			if (!fire.particleCards || fuel.flameSamples >= kFlameSamples || fire.tooSmall)
				continue;
			if (!Alive(fire)) {
				fuel.flameSamples = kFlameSamples;  // gone: whatever was measured stands (the fire is re-classified anyway)
				continue;
			}
			float top = -FLT_MAX;
			for (auto* card : fire.cards) {
				if (!card)
					continue;
				const auto& b = card->worldBound;
				if (b.radius > 0.0f)
					top = std::max(top, b.center.z + b.radius);
			}
			const float before = fuel.flameTop;
			if (top > -FLT_MAX)
				fuel.flameTop = std::max(fuel.flameTop, top);
			fuel.flameSamples++;
			fuel.nextFrame = frameIndex + kFlameSampleInterval;
			if (fuel.flameSamples >= kFlameSamples || fuel.flameTop > before + 1.0f)
				logger::debug("[VolumetricFire] flame sample {:08X} {}/{}: particle top z {:.0f}, kept {:.0f}", id, fuel.flameSamples, kFlameSamples, top, fuel.flameTop);
			continue;
		}
		auto ref = fire.ref.get();
		if (!ref || ref->GetPosition().GetDistance(a_eye) > settings.MaxDistance + 2000.0f)
			continue;
		ProbeFuel(id, fire);
		if (fuel.done && fire.particleCards)
			fuel.nextFrame = frameIndex + kFlameSampleInterval;
		if (++probes >= 4)  // a few walks per frame
			break;
	}
}

// fires on the same fuel are one group, one volume: their fuel footprints overlap or lie within mergeGap (XY) and their tops
// within mergeTop (z), joined transitively - Embers XD and JK's place many fire references along one hearth, each with its
// own log mesh, so grouping by the fuel's reference split one hearth into eleven. The footprint is the fuel's, the bottom
// its top surface, the height the tallest original flame's (measured once per fire), capped at heightCap x the footprint's
// short side. Fires with no fuel (flame foot) and torches are not grouped: they keep the per-fire path
std::vector<VolumetricFire::Group> VolumetricFire::BuildGroups(const RE::NiPoint3& a_eye, std::vector<ProbeBox>& a_boxes)
{
	using How = Tracked::Fuel::How;
	std::vector<Group> groups;
	std::vector<std::pair<RE::FormID, Tracked*>> fuelled;
	const float reach = std::max(settings.MaxDistance, settings.SmallDistance) + 2000.0f;
	for (auto& [id, fire] : tracked) {
		fire.grouped = false;
		const auto how = fire.fuel.how;
		if (how == How::kNone || how == How::kSmall || how == How::kFoot || !fire.fuel.done || fire.kind >= kinds.size() || !Alive(fire))
			continue;
		if (fire.particleCards && fire.fuel.flameSamples < kFlameSamples)
			continue;  // its height is still being sampled: its cards stay until then
		auto ref = fire.ref.get();
		if (!ref || ref->GetPosition().GetDistance(a_eye) > reach)
			continue;
		fuelled.emplace_back(id, &fire);
	}
	// a fixed order (FormID), so the groups and their members come out the same every frame
	std::sort(fuelled.begin(), fuelled.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
	const size_t n = fuelled.size();
	std::vector<size_t> parent(n);
	for (size_t i = 0; i < n; i++)
		parent[i] = i;
	auto findRoot = [&](size_t a_i) {
		while (parent[a_i] != a_i) {
			parent[a_i] = parent[parent[a_i]];
			a_i = parent[a_i];
		}
		return a_i;
	};
	const float gap = std::max(detection.mergeGap, 0.0f);
	for (size_t i = 0; i < n; i++) {
		const auto& a = fuelled[i].second->fuel;
		for (size_t j = i + 1; j < n; j++) {
			const auto& b = fuelled[j].second->fuel;
			if (std::abs(a.topZ - b.topZ) > detection.mergeTop)
				continue;
			if (a.lo.x > b.hi.x + gap || b.lo.x > a.hi.x + gap || a.lo.y > b.hi.y + gap || b.lo.y > a.hi.y + gap)
				continue;
			const size_t ra = findRoot(i), rb = findRoot(j);
			if (ra != rb)
				parent[std::max(ra, rb)] = std::min(ra, rb);  // the lowest FormID's root: stable
		}
	}
	std::map<size_t, size_t> slot;  // root -> group index, in FormID order
	for (size_t i = 0; i < n; i++) {
		const size_t r = findRoot(i);
		auto [it, added] = slot.emplace(r, groups.size());
		if (added)
			groups.emplace_back();
		auto& g = groups[it->second];
		auto* f = fuelled[i].second;
		g.members.push_back(fuelled[i]);
		Grow(g.lo, g.hi, f->fuel.lo);
		Grow(g.lo, g.hi, f->fuel.hi);
		g.top = std::max(g.top, f->fuel.topZ);
		g.flameTop = std::max(g.flameTop, f->fuel.flameTop);
		g.foot = std::min(g.foot, f->fuel.flameFoot);
		g.how = std::min(g.how, f->fuel.how);  // the best tier any member found
		f->grouped = true;
	}
	for (auto& g : groups) {
		const float ex = std::max(g.hi.x - g.lo.x, 1.0f), ey = std::max(g.hi.y - g.lo.y, 1.0f);
		const float width = std::min(ex, ey);
		// the flames root in the middle of the fuel pile (they burn among the logs, not on top of them), never below the
		// original flames' own foot
		g.base = std::min(0.5f * (g.lo.z + g.top), g.top);
		if (g.foot < FLT_MAX)
			g.base = std::max(g.base, std::min(g.foot, g.top));
		// the cards' bounds run past the visible flame (transparent tips): only their visible share is the flame's height
		const float flameHeight = detection.flameVisible * (g.flameTop - g.base);
		const float cap = detection.heightCap * width;
		g.height = std::max(std::min(flameHeight, cap), std::max(detection.minFlameHeight, 1.0f));
		std::string ids;
		for (auto& [id, f] : g.members)
			ids += std::format("{}{:08X} ({})", ids.empty() ? "" : ", ", id, HowName(f->fuel.how));
		const std::string key = std::format("{:08X}", g.members.front().first);
		const std::string line = std::format("group {}: {} fire(s) [{}]; fuel {}; footprint {:.0f} x {:.0f} at ({:.0f}, {:.0f}), top z {:.0f}; flame top z {:.0f}, flame height {:.0f}, cap {:.0f} ({:.1f} x width {:.0f}); volume {:.0f} x {:.0f} x {:.0f}, flame root z {:.0f} (fuel z {:.0f}..{:.0f}, flame foot {:.0f}){}{}",
			key, g.members.size(), ids, HowName(g.how), ex, ey, 0.5f * (g.lo.x + g.hi.x), 0.5f * (g.lo.y + g.hi.y), g.top, g.flameTop, flameHeight, cap, detection.heightCap, width,
			ex, ey, g.height, g.base, g.lo.z, g.top, g.foot < FLT_MAX ? g.foot : 0.0f, flameHeight > cap ? " (capped)" : "", flameHeight < g.height ? " (raised to the minimum)" : "");
		// one line per distinct volume: a group whose volume keeps changing logs again (up to 20 times) - the jump check
		if (auto& count = groupLineCount[key]; count < 20 && groupLogged.insert(line).second) {
			logger::info("[VolumetricFire] {}{}", line, count ? std::format(" (change {} for this group)", count) : std::string{});
			count++;
		}
		if (!detection.fuelBoxes)
			continue;
		const RE::NiPoint3 centre{ 0.5f * (g.lo.x + g.hi.x), 0.5f * (g.lo.y + g.hi.y), g.top };
		if (centre.GetDistance(a_eye) > settings.MaxDistance || ex > 1500.0f || ey > 1500.0f || g.hi.z - g.lo.z > 1500.0f)
			continue;  // no fire is this big: a bad read (logged above), not a box to draw across the room
		const float3 fuelColour = g.how <= How::kNeighbourWood ? float3{ 0.1f, 1.0f, 0.1f } : float3{ 1.0f, 0.45f, 0.0f };
		a_boxes.push_back({ g.lo, { g.hi.x, g.hi.y, std::max(g.hi.z, g.lo.z + 1.0f) }, fuelColour });                          // the fuel
		a_boxes.push_back({ { g.lo.x, g.lo.y, g.base }, { g.hi.x, g.hi.y, g.base + g.height }, float3{ 0.1f, 0.8f, 1.0f } });  // the volume's flames
	}
	groupsLastFrame = groups.size();
	return groups;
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

	clockSeconds += globals::game::deltaTime ? static_cast<double>(*globals::game::deltaTime) : 1.0 / 60.0;

	frameIndex++;
	globals::profiler->BeginPass("VolumetricFire::Scan");
	ScanFires();
	globals::profiler->EndPass();

	// the nearest fires within range, with their boxes; the others show their mesh flames
	const auto& fb = globals::game::frameBufferCached;
	const float4 eye4 = fb.GetCameraPosAdjust();
	const RE::NiPoint3 eye{ eye4.x, eye4.y, eye4.z };

	// each fire's fuel (found once per fire), and the fires on the same fuel grouped: one volume per group
	ProbeAll(eye);
	std::vector<ProbeBox> probeBoxes;
	const auto groups = BuildGroups(eye, probeBoxes);

	struct Draw
	{
		Tracked* fire;  // the per-fire path's fire (a group's: its first member)
		float distance;
		RE::NiPoint3 bottom;  // world
		float3 size;
		float yaw;
		float phase;
		float gain;            // this fire / tile's own brightness (0.85 .. 1.1): a row of fires is not one even band
		bool isSmall = false;  // a torch: its own budget, not merged with neighbours
		bool fadeLo = false;   // a line's end piece: fade toward its y = 0 / y = 1 end
		bool fadeHi = false;
		uint32_t kind = 0;  // what is drawn: the kind and the look read off the cards (a group: its members' average)
		float speed = 1.0f;
		float fireGain = 1.0f;
		float3 tint = { 1.0f, 1.0f, 1.0f };
	};
	auto lookOf = [](Draw& d, const Tracked& f) {
		d.kind = f.kind;
		d.speed = f.speed;
		d.fireGain = f.gain;
		d.tint = f.tint;
	};
	std::vector<Draw> draws;
	for (auto& [id, fire] : tracked) {
		auto ref = fire.ref.get();
		if (!ref || !fire.root || ref->Get3D() != fire.root || fire.kind >= kinds.size()) {
			SetCardsHidden(fire, false);
			continue;
		}
		if (fire.grouped)
			continue;  // drawn with its fuel group below
		// the per-fire path is only for torches and fires with no fuel; a fire whose fuel is not found yet (or whose particle
		// flames are still being sampled) keeps its own flames until its group is ready - it never draws twice in two places
		if (!fire.tooSmall && !(fire.fuel.done && fire.fuel.how == Tracked::Fuel::How::kFoot)) {
			SetCardsHidden(fire, false);
			continue;
		}
		// far off (every loaded fire is tracked): skipped before its cards are measured
		if (ref->GetPosition().GetDistance(eye) > std::max(settings.MaxDistance, settings.SmallDistance) + 2000.0f) {
			SetCardsHidden(fire, false);
			continue;
		}
		const auto fp = Measure(fire.cards, detection.tileRatio, detection.maxTiles);
		const RE::NiPoint3 center = (fp.lo + fp.hi) * 0.5f;
		const auto& kind = kinds[fire.kind];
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
			for (auto& b : fire.bed) {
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
		if (center.GetDistance(eye) > (kind.isSmall ? settings.SmallDistance : settings.MaxDistance)) {
			SetCardsHidden(fire, false);
			continue;
		}
		if (kind.isSmall) {
			// a torch: the flame's real height from its card (the card's bound is its diagonal, inflated), anchored at the
			// flame's foot, one volume, no tiles
			float cardRadius = 0.0f;
			RE::NiPoint3 cardCenter{};
			for (auto& card : fire.cards) {
				if (card->worldBound.radius > cardRadius) {
					cardRadius = card->worldBound.radius;
					cardCenter = card->worldBound.center;
				}
			}
			const float flameHeight = std::max(cardRadius * detection.smallHeightPerRadius, 1.0f);
			const float scale = flameHeight / std::max(kind.refFlameHeight, 1.0f) * settings.SizeScale / 0.8f;
			Draw d;
			d.fire = &fire;
			lookOf(d, fire);
			d.distance = cardCenter.GetDistance(eye);
			d.size = { kind.sizeUnits.x * scale, kind.sizeUnits.y * scale, kind.sizeUnits.z * scale };
			d.bottom = { cardCenter.x, cardCenter.y, cardCenter.z - kind.anchorDrop * flameHeight + kind.originUnits.z * scale };
			d.yaw = ref->GetAngleZ();
			d.phase = fire.phase;
			d.gain = 1.0f;
			d.isSmall = true;
			draws.push_back(d);
			continue;
		}
		// a long footprint (a hearth, a pit) is cut into tiles along its length, each a fire of the footprint's width with its
		// own point of the loop, so neighbours do not flicker in sync
		float radius = std::max(0.5f * (fp.tiles > 1 || kind.line ? fp.width : fp.length), 1.0f);
		// big vanilla cards: no wider than the wood, and no wider than the largest flame card itself (a card's bound is its
		// half-diagonal, so its half-width is the bound over sqrt 2) - a flat coal base's bound can be wider than the fire
		float cardRadius = 0.0f;
		for (auto& card : fire.cards)
			cardRadius = std::max(cardRadius, card->worldBound.radius);
		if (bed.valid && !kind.line && fp.tiles == 1) {
			radius = std::min(radius, std::max(bed.radius, 8.0f));
			if (cardRadius > 1.0f)
				radius = std::min(radius, std::max(cardRadius * 0.7071f, 8.0f));
		}
		float scale = radius / std::max(kind.refFlameRadius, 1.0f) * settings.SizeScale;
		int tiles = fp.tiles;
		float lineYaw = 0.0f;
		float length = fp.length;
		if (kind.line) {
			// a line kind: the burning area only - the cards' bound is inflated by their spheres, so it is narrowed (60 %) and
			// its ends inset (15 % each); pieces laid end to end along the length (the kind's Y along the long axis)
			length = 0.7f * fp.length;
			scale = std::max(0.6f * fp.width, 1.0f) / std::max(kind.refWidth, 1.0f) * settings.SizeScale;
			tiles = std::clamp(static_cast<int>(std::round(length / std::max(kind.sizeUnits.y * scale * 0.85f, 1.0f))), 1, std::max(detection.maxTiles, 1));
			lineYaw = fp.alongX ? -1.5707963f : 0.0f;
		}
		// the visible flames no taller than the cards' own bound (a hearth's flames fill about half its box, a campfire's 45 %;
		// the bound is a sphere's, so a hearth takes 75 % of it)
		scale = std::min(scale, (kind.line ? 0.75f : 1.0f) * fp.height / std::max((kind.line ? 0.5f : kFlameShare) * kind.sizeUnits.z, 1.0f));
		const float step = length / static_cast<float>(tiles);  // tiles sit a footprint width apart; the jitter leaves gaps
		for (int t = 0; t < tiles; t++) {
			RE::NiPoint3 c = center;
			const float offset = (static_cast<float>(t) + 0.5f) * step - 0.5f * length;
			if (tiles > 1)
				(fp.alongX ? c.x : c.y) += offset;
			// each fire and tile its own height (0.8 .. 1.05): a row of fires is not one even sheet
			const uint32_t h = (id * 2654435761u) ^ (static_cast<uint32_t>(t + 1) * 40503u);
			const float tileScale = scale * (0.8f + 0.25f * static_cast<float>(h % 1000u) / 1000.0f);
			Draw d;
			d.fire = &fire;
			lookOf(d, fire);
			d.distance = c.GetDistance(eye);
			d.size = { kind.sizeUnits.x * tileScale, kind.sizeUnits.y * tileScale, kind.sizeUnits.z * tileScale };
			d.bottom = { c.x + kind.originUnits.x * tileScale, c.y + kind.originUnits.y * tileScale, c.z - kind.anchorDrop * radius + kind.originUnits.z * tileScale };
			if (bed.valid) {
				// vanilla meshes: big cards or particle emitters put the bound's centre high - the flames start in the wood
				if (fire.particleCards && tiles == 1) {
					d.bottom.x = bed.center.x + kind.originUnits.x * tileScale;
					d.bottom.y = bed.center.y + kind.originUnits.y * tileScale;
				}
				d.bottom.z = std::min(d.bottom.z, bed.top + kind.originUnits.z * tileScale);
			}
			d.yaw = kind.line ? lineYaw + (t % 2 ? 3.14159265f : 0.0f) : ref->GetAngleZ() + 1.7f * static_cast<float>(t);
			d.phase = fire.phase + 7.3f * static_cast<float>(t);
			d.gain = 0.85f + 0.25f * static_cast<float>((h / 1000u) % 1000u) / 1000.0f;
			// a line's two end pieces fade out toward their outer end (no full-height tongues leaning out at the ends); a piece
			// turned round (odd t) has its outer end at the other side of its box
			if (kind.line) {
				const bool first = t == 0, last = t == tiles - 1;
				const bool flipped = (t % 2) != 0;
				d.fadeLo = (first && !flipped) || (last && flipped);
				d.fadeHi = (last && !flipped) || (first && flipped);
			}
			if (t == 0 && drawLogged.insert(id).second)
				logger::info("[VolumetricFire] draw {:08X}: tiles {}; radius {:.0f} (bed {} r {:.0f} top {:.0f}; card r {:.0f}); fp {:.0f} x {:.0f} x {:.0f}; scale {:.3f}; size {:.0f} x {:.0f} x {:.0f}; bottom ({:.0f}, {:.0f}, {:.0f}); center z {:.0f}",
					id, tiles, radius, bed.valid ? fire.bed.size() : 0, bed.radius, bed.top, cardRadius, fp.width, fp.length, fp.height, scale, d.size.x, d.size.y, d.size.z, d.bottom.x, d.bottom.y, d.bottom.z, center.z);
			draws.push_back(d);
		}
	}
	// fires stacked on one spot (a long fire pit is several overlapping Embers fires) share one volume: a fire whose anchor
	// lies inside an already kept fire's flame footprint is not drawn again, but its cards are still hidden (the neighbour
	// covers it) - otherwise the overlapping volumes add up to an over-bright blob. Which one survives must not depend on
	// the camera (nearest-first made the volume flip between two fires' places as the view turned): the lowest first, so
	// the fire that sits in the logs wins over one stacked above them (a fire placed higher on the pile otherwise floats
	// over it), then the largest, ties by position; only then the survivors are ranked by distance for the fire limits
	std::sort(draws.begin(), draws.end(), [](const Draw& a, const Draw& b) {
		const float az = std::floor(a.bottom.z), bz = std::floor(b.bottom.z);  // whole units: a strict weak order
		if (az != bz)
			return az < bz;
		if (a.size.x != b.size.x)
			return a.size.x > b.size.x;
		if (a.bottom.x != b.bottom.x)
			return a.bottom.x < b.bottom.x;
		return a.bottom.y < b.bottom.y;
	});
	std::vector<Draw> survivors;
	std::vector<Tracked*> covered;
	for (auto& d : draws) {
		bool overlaps = false;
		if (!d.isSmall) {
			for (auto& k : survivors) {
				if (k.fire == d.fire || k.isSmall)
					continue;
				const float dx = d.bottom.x - k.bottom.x, dy = d.bottom.y - k.bottom.y;
				const float r = 0.5f * kFlameFootprint * std::min(d.size.x, k.size.x);
				if (dx * dx + dy * dy < r * r) {
					overlaps = true;
					break;
				}
			}
		}
		if (overlaps)
			covered.push_back(d.fire);
		else
			survivors.push_back(d);
	}
	// what competes for the fire limits: each per-fire draw on its own, each fuel group as a whole (all its pieces, all its
	// fires' flames hidden or shown together)
	struct Unit
	{
		float distance = 0.0f;
		bool isSmall = false;
		std::vector<Draw> draws;
		std::vector<Tracked*> fires;
	};
	std::vector<Unit> units;
	units.reserve(survivors.size() + groups.size());
	for (auto& d : survivors)
		units.push_back({ d.distance, d.isSmall, { d }, { d.fire } });
	for (auto& g : groups) {
		Unit u;
		for (auto& m : g.members)
			u.fires.push_back(m.second);
		const RE::NiPoint3 centre{ 0.5f * (g.lo.x + g.hi.x), 0.5f * (g.lo.y + g.hi.y), g.top };
		u.distance = centre.GetDistance(eye);
		const float ex = std::max(g.hi.x - g.lo.x, 1.0f), ey = std::max(g.hi.y - g.lo.y, 1.0f);
		if (u.distance > settings.MaxDistance || ex > 1500.0f || ey > 1500.0f) {
			for (auto* f : u.fires)
				SetCardsHidden(*f, false);
			continue;
		}
		const bool alongX = ex >= ey;
		const float length = std::max(ex, ey), width = std::min(ex, ey);
		// a footprint much longer than wide (a hearth, a long pit) burns the line kind laid along the fuel when one is installed,
		// else copies of the round kind end to end; the others one copy of the round kind. Falls back to any large kind
		const bool wantLine = length > detection.tileRatio * width;
		uint32_t kindIndex = UINT32_MAX;
		for (uint32_t k = 0; k < kinds.size(); k++) {
			if (!kinds[k].isSmall && kinds[k].line == wantLine) {
				kindIndex = k;
				break;
			}
		}
		for (uint32_t k = 0; k < kinds.size() && kindIndex == UINT32_MAX; k++) {
			if (!kinds[k].isSmall)
				kindIndex = k;
		}
		if (kindIndex == UINT32_MAX) {
			for (auto* f : u.fires)
				SetCardsHidden(*f, false);
			continue;
		}
		const auto& kind = kinds[kindIndex];
		// the look: the members' average (one fire, one look)
		Draw base{};
		base.fire = g.members.front().second;
		base.kind = kindIndex;
		base.speed = base.fireGain = 0.0f;
		base.tint = { 0.0f, 0.0f, 0.0f };
		for (auto* f : u.fires) {
			base.speed += f->speed;
			base.fireGain += f->gain;
			base.tint = { base.tint.x + f->tint.x, base.tint.y + f->tint.y, base.tint.z + f->tint.z };
		}
		const float inv = 1.0f / static_cast<float>(u.fires.size());
		base.speed *= inv;
		base.fireGain *= inv;
		base.tint = { base.tint.x * inv, base.tint.y * inv, base.tint.z * inv };
		base.phase = base.fire->phase;
		base.gain = 1.0f;
		base.distance = u.distance;
		const float sizeScale = settings.SizeScale / 0.8f;  // 0.8 (the default) = the fuel's own footprint
		const uint32_t key = g.members.front().first;
		if (!kind.line) {
			// the kind's fire at its own proportions, never stretched: its flame band (flameBase..flameTop of the box) as tall as
			// the original flame, flameBase on the fuel top, and its flames (refFlameRadius) no wider than widthCap x the fuel.
			// A long fuel bed gets copies end to end along its length, each at its own point of the loop
			const float flameWidth = 2.0f * std::max(kind.refFlameRadius, 1.0f);
			const float s = std::min(g.height / std::max((kind.flameTop - kind.flameBase) * kind.sizeUnits.z, 1.0f), detection.widthCap * width / flameWidth) * sizeScale;
			const int tiles = wantLine ? std::clamp(static_cast<int>(std::round(length / std::max(0.9f * flameWidth * s, 1.0f))), 1, std::max(detection.maxTiles, 1)) : 1;
			const float step = length / static_cast<float>(tiles);
			for (int t = 0; t < tiles; t++) {
				const uint32_t h = (key * 2654435761u) ^ (static_cast<uint32_t>(t + 1) * 40503u);
				const float st = tiles > 1 ? s * (0.85f + 0.15f * static_cast<float>(h % 1000u) / 1000.0f) : s;  // each copy its own height
				Draw d = base;
				RE::NiPoint3 c = centre;
				if (tiles > 1)
					(alongX ? c.x : c.y) += (static_cast<float>(t) + 0.5f) * step - 0.5f * length;
				d.size = { kind.sizeUnits.x * st, kind.sizeUnits.y * st, kind.sizeUnits.z * st };
				d.bottom = { c.x, c.y, g.base - kind.flameBase * d.size.z + kind.originUnits.z * st };
				d.yaw = static_cast<float>((h >> 8) % 628u) * 0.01f;  // copies turned apart: no two show the same side
				if (t > 0) {
					d.phase = base.phase + 7.3f * static_cast<float>(t);
					d.gain = 0.85f + 0.25f * static_cast<float>((h / 1000u) % 1000u) / 1000.0f;
				}
				u.draws.push_back(d);
			}
		} else {
			// line pieces end to end along the fuel's long axis, each the fuel's width across, the original flame's height
			const float s = width / std::max(kind.refWidth, 1.0f) * sizeScale;
			const int tiles = std::clamp(static_cast<int>(std::round(length / std::max(kind.sizeUnits.y * s * 0.85f, 1.0f))), 1, std::max(detection.maxTiles, 1));
			const float step = length / static_cast<float>(tiles);
			const float sy = step / std::max(0.85f * kind.sizeUnits.y, 1.0f) * sizeScale;
			const float sz = g.height / std::max((kind.flameTop - kind.flameBase) * kind.sizeUnits.z, 1.0f) * sizeScale;
			const float lineYaw = alongX ? -1.5707963f : 0.0f;
			for (int t = 0; t < tiles; t++) {
				Draw d = base;
				RE::NiPoint3 c = centre;
				(alongX ? c.x : c.y) += (static_cast<float>(t) + 0.5f) * step - 0.5f * length;
				const uint32_t h = (key * 2654435761u) ^ (static_cast<uint32_t>(t + 1) * 40503u);
				const float zt = sz * (0.85f + 0.15f * static_cast<float>(h % 1000u) / 1000.0f);  // each piece its own height
				d.size = { kind.sizeUnits.x * s, kind.sizeUnits.y * sy, kind.sizeUnits.z * zt };
				d.bottom = { c.x, c.y, g.base - kind.flameBase * kind.sizeUnits.z * zt + kind.originUnits.z * zt };
				d.yaw = lineYaw + (t % 2 ? 3.14159265f : 0.0f);
				d.phase = base.phase + 7.3f * static_cast<float>(t);
				d.gain = 0.85f + 0.25f * static_cast<float>((h / 1000u) % 1000u) / 1000.0f;
				const bool first = t == 0, last = t == tiles - 1, flipped = (t % 2) != 0;
				d.fadeLo = (first && !flipped) || (last && flipped);
				d.fadeHi = (last && !flipped) || (first && flipped);
				u.draws.push_back(d);
			}
		}
		if (drawLogged.insert(key).second)
			logger::info("[VolumetricFire] draw group {:08X}: {} fire(s), kind {}, {} piece(s); footprint {:.0f} x {:.0f}, flame height {:.0f}; piece size {:.0f} x {:.0f} x {:.0f}, bottom ({:.0f}, {:.0f}, {:.0f}); gain {:.2f} speed {:.2f}",
				key, u.fires.size(), kind.name, u.draws.size(), ex, ey, g.height, u.draws.front().size.x, u.draws.front().size.y, u.draws.front().size.z,
				u.draws.front().bottom.x, u.draws.front().bottom.y, u.draws.front().bottom.z, base.fireGain, base.speed);
		units.push_back(std::move(u));
	}
	// nearest first; ties by the first fire's FormID-ordered position, so the choice does not depend on map order
	std::stable_sort(units.begin(), units.end(), [](const Unit& a, const Unit& b) { return a.distance < b.distance; });
	draws.clear();
	int smallKept = 0, largeKept = 0;
	for (auto& u : units) {
		// a kind whose frames are not resident yet (its load is running) keeps the mesh flames until they are
		bool draw = u.isSmall ? smallKept < settings.MaxSmallFires : largeKept < settings.MaxFires;
		for (size_t i = 0; draw && i < u.draws.size(); i++)
			draw = KindReady(u.draws[i].kind);
		if (draw) {
			draws.insert(draws.end(), u.draws.begin(), u.draws.end());
			(u.isSmall ? smallKept : largeKept)++;
			for (auto* f : u.fires)
				SetCardsHidden(*f, settings.HideFlameCards);
		} else {
			for (auto* f : u.fires)
				SetCardsHidden(*f, false);
		}
	}
	for (auto* f : covered)
		SetCardsHidden(*f, settings.HideFlameCards && !draws.empty());
	ReleaseKinds(true);
	if (draws.empty() && probeBoxes.empty())
		return;

	// far to near: each pass blends over the ones behind it
	std::reverse(draws.begin(), draws.end());

	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC mainDesc{};
	main.texture->GetDesc(&mainDesc);
	const float2 dyn = Util::ConvertToDynamic(float2{ static_cast<float>(mainDesc.Width), static_cast<float>(mainDesc.Height) });

	Effects11Util::D3D11FullStateBackup backup;
	backup.Save(context);

	globals::profiler->BeginPass("VolumetricFire");

	D3D11_VIEWPORT viewport{ 0.0f, 0.0f, dyn.x, dyn.y, 0.0f, 1.0f };
	context->RSSetViewports(1, &viewport);
	context->RSSetState(rasterState.get());
	ID3D11RenderTargetView* rtv = main.RTV;
	context->OMSetRenderTargets(1, &rtv, nullptr);
	context->OMSetBlendState(blendState.get(), nullptr, 0xFFFFFFFF);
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

	const Matrix& viewProj = fb.GetCameraViewProj();
	// a box's screen rectangle (the whole screen when a corner is behind the camera); false = off screen
	auto screenRect = [&](const float4& a_boxCenter, const float3& a_size, float a_c, float a_s, D3D11_RECT& rect) {
		rect = { 0, 0, static_cast<LONG>(dyn.x), static_cast<LONG>(dyn.y) };
		float2 smin{ FLT_MAX, FLT_MAX }, smax{ -FLT_MAX, -FLT_MAX };
		for (int i = 0; i < 8; i++) {
			const float lx = ((i & 1) ? 0.5f : -0.5f) * a_size.x, ly = ((i & 2) ? 0.5f : -0.5f) * a_size.y, lz = (i & 4) ? a_size.z : 0.0f;
			const float3 p{ a_boxCenter.x + a_c * lx - a_s * ly, a_boxCenter.y + a_s * lx + a_c * ly, a_boxCenter.z + lz };
			const float4 h = float4::Transform(float4{ p.x, p.y, p.z, 1.0f }, viewProj.Transpose());
			if (h.w <= 1.0f)
				return true;
			const float2 ndc{ h.x / h.w, h.y / h.w };
			smin = { std::min(smin.x, ndc.x), std::min(smin.y, ndc.y) };
			smax = { std::max(smax.x, ndc.x), std::max(smax.y, ndc.y) };
		}
		if (smax.x < -1.0f || smin.x > 1.0f || smax.y < -1.0f || smin.y > 1.0f)
			return false;
		rect.left = static_cast<LONG>(std::floor((std::clamp(smin.x, -1.0f, 1.0f) * 0.5f + 0.5f) * dyn.x));
		rect.right = static_cast<LONG>(std::ceil((std::clamp(smax.x, -1.0f, 1.0f) * 0.5f + 0.5f) * dyn.x));
		rect.top = static_cast<LONG>(std::floor((0.5f - std::clamp(smax.y, -1.0f, 1.0f) * 0.5f) * dyn.y));
		rect.bottom = static_cast<LONG>(std::ceil((0.5f - std::clamp(smin.y, -1.0f, 1.0f) * 0.5f) * dyn.y));
		return true;
	};
	for (auto& d : draws) {
		if (d.kind >= kinds.size() || kinds[d.kind].frames.empty())
			continue;
		const auto& kind = kinds[d.kind];
		// the two frames either side of this moment and the blend between them (the data keeps every other simulated frame)
		const double t = (clockSeconds * d.speed + d.phase) * kind.fps;
		const uint32_t count = static_cast<uint32_t>(kind.frames.size());
		const uint32_t frame = static_cast<uint32_t>(t) % count;
		const uint32_t next = (frame + 1) % count;
		const float blend = static_cast<float>(t - std::floor(t));

		FireCB data{};
		const float c = std::cos(d.yaw), s = std::sin(d.yaw);
		data.BoxCenter = { d.bottom.x - eye.x, d.bottom.y - eye.y, d.bottom.z - eye.z, c };
		data.BoxSize = { d.size.x, d.size.y, d.size.z, s };
		// the look's per-cm values stay per source cm: cm of the source volume per game unit at this fire's size
		const float cmPerUnit = kind.resolution.z * kind.voxelCm / std::max(d.size.z, 1.0f);
		data.VolRes = { kind.resolution.x, kind.resolution.y, kind.resolution.z, cmPerUnit };
		data.Screen = { dyn.x, dyn.y, 1.0f / dyn.x, 1.0f / dyn.y };
		for (int i = 0; i < 8; i++)
			data.P[i] = kind.p[i];
		data.P[0].w *= settings.Intensity * d.fireGain * d.gain;
		data.P[3].w *= settings.FlameOpacity;
		data.P[10] = { kind.cool.x * settings.FlameOpacity * settings.DarkShading, kind.cool.y, kind.cool.z, kMaxLod };
		data.P[1].y = std::max(settings.CoreBoost, 0.0f);  // the hot core
		// the cards' emissive hue, a quarter of the way: a blue or green fire mod reads as such, a white one changes nothing
		const float3 tint{ 0.75f + 0.25f * d.tint.x, 0.75f + 0.25f * d.tint.y, 0.75f + 0.25f * d.tint.z };
		data.P[8] = { settings.Highlight, tint.x, tint.y, tint.z };
		data.P[9] = { settings.TopFade, Util::IsInterior() ? settings.IndoorSmoke : 1.0f, d.fadeLo ? 1.0f : 0.0f, d.fadeHi ? 1.0f : 0.0f };
		// torches march at the low step and without the smoke shadow taps: dozens of sconces stay cheap
		const int quality = d.isSmall ? 0 : std::clamp(settings.Quality, 0, 3);
		data.P[6].x = kStepVox[quality];
		data.P[6].y = kMaxSteps[quality];
		if (d.isSmall)
			data.P[4].w = 0.0f;
		data.P[6].z = kind.densityPeak;
		data.P[1].x = kind.flamePeak;
		for (size_t i = 0; i < kind.gradient.size(); i++)
			data.Grad[i] = kind.gradient[i];
		data.Misc = { static_cast<float>(kind.gradient.size()), blend, 0.0f, static_cast<float>(globals::state->frameCount % 64u) };
		fireCB->Update(data);

		// the box's screen rectangle (the whole screen when a corner is behind the camera)
		D3D11_RECT rect{};
		if (!screenRect(data.BoxCenter, d.size, c, s, rect))
			continue;  // off screen
		context->RSSetScissorRects(1, &rect);

		ID3D11ShaderResourceView* srvs[3]{ depthSRV, kind.frames[frame].get(), kind.frames[next].get() };
		context->PSSetShaderResources(0, 3, srvs);
		context->Draw(3, 0);
		drawnLastFrame++;
	}

	globals::profiler->EndPass();

	// the fuel probe's outline boxes (fuel green / orange / red, the computed volume cyan): edges only, seen through the scene
	if (!probeBoxes.empty()) {
		globals::profiler->BeginPass("VolumetricFire::Probe");
		ID3D11ShaderResourceView* depthOnly[3]{ depthSRV, nullptr, nullptr };
		context->PSSetShaderResources(0, 3, depthOnly);
		for (auto& b : probeBoxes) {
			const float3 size{ std::max(b.hi.x - b.lo.x, 1.0f), std::max(b.hi.y - b.lo.y, 1.0f), std::max(b.hi.z - b.lo.z, 1.0f) };
			FireCB data{};
			data.BoxCenter = { 0.5f * (b.lo.x + b.hi.x) - eye.x, 0.5f * (b.lo.y + b.hi.y) - eye.y, b.lo.z - eye.z, 1.0f };
			data.BoxSize = { size.x, size.y, size.z, 0.0f };
			data.VolRes = { 1.0f, 1.0f, 1.0f, 1.0f };
			data.Screen = { dyn.x, dyn.y, 1.0f / dyn.x, 1.0f / dyn.y };
			data.P[8] = { 0.0f, b.colour.x, b.colour.y, b.colour.z };
			data.Misc = { 0.0f, 0.0f, 1.0f, 0.0f };  // z: outline mode
			D3D11_RECT rect{};
			if (!screenRect(data.BoxCenter, size, 1.0f, 0.0f, rect))
				continue;
			fireCB->Update(data);
			context->RSSetScissorRects(1, &rect);
			context->Draw(3, 0);
		}
		globals::profiler->EndPass();
	}

	ID3D11ShaderResourceView* nullSRVs[3]{};
	context->PSSetShaderResources(0, 3, nullSRVs);

	backup.Restore(context);
	backup.Release();
}

#undef I18N_KEY_PREFIX
