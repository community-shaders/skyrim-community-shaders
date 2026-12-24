#include "RTGI.h"

#include <DDSTextureLoader.h>

#include "CloudShadows.h"
#include "Deferred.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IBL.h"
#include "LightLimitFix.h"
#include "PhysicalSky.h"
#include "ShaderCache.h"
#include "State.h"
#include "TerrainShadows.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.rtgi."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RTGI::Settings,
	ProbeSpacing,
	UpdateTime,
	Hysteresis,
	SkyIntensity,
	MultiBounce,
	AmbientOcclusion,
	NormalBias,
	ViewBias,
	SurfaceDistance,
	DebugView,
	DebugCascade,
	LogStatistics)

namespace
{
	constexpr float kUnitsPerMetre = 1.0f / Util::Units::GAME_UNIT_TO_M;
	constexpr uint kIrradianceTile = 8;
	constexpr uint kDistanceTile = 16;
	constexpr uint kRadianceTile = 32;
	constexpr uint kBlock = 8;
	constexpr uint kEventRetrace = 1;
	constexpr uint kEventInactive = 2;
	constexpr uint kEventActive = 3;
	constexpr uint kDebugMatch = 6;
	constexpr uint kDebugProbes = 8;
	constexpr uint kDebugScreenColor = 10;
	constexpr uint kDebugViews = 13;
	constexpr uint kSceneViews = 24;
	constexpr uint kFilteredSkyView = 19;
	constexpr uint kDepthView = 12;
	constexpr uint kForwardOcclusionView = 58;
	constexpr uint kForwardGridView = 59;
	constexpr uint kForwardView = 50;  // The first of those the game's shaders read
	constexpr uint kForwardViews = 4;
	constexpr uint kForwardRadianceView = 30;  // The surroundings follow
	constexpr uint kForwardSkyView = 56;       // The broad atlas follows
	constexpr uint kIrradianceView = 14;
	constexpr uint kMaxOutputs = 8;
	constexpr uint kCubeFaces = 6;
	constexpr uint kMissedArguments = 4;  // The groups to dispatch, then how many pixels they gather

	int FloorDivide(float a_value, float a_divisor)
	{
		return static_cast<int>(std::floor(a_value / a_divisor));
	}

	uint DivideRoundUp(uint a_value, uint a_divisor)
	{
		return (a_value + a_divisor - 1) / a_divisor;
	}

	template <class T>
	std::unique_ptr<StructuredBuffer> MakeBuffer(uint a_count, const char* a_name, bool a_dynamic = false)
	{
		auto buffer = std::make_unique<StructuredBuffer>(StructuredBufferDesc<T>(static_cast<std::uint64_t>(a_count), !a_dynamic, a_dynamic), a_count, a_name);
		buffer->CreateSRV();
		if (!a_dynamic)
			buffer->CreateUAV();
		return buffer;
	}

	std::unique_ptr<Texture2D> MakeTexture(uint a_width, uint a_height, DXGI_FORMAT a_format, const char* a_name)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_width;
		desc.Height = a_height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		auto texture = std::make_unique<Texture2D>(desc, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = a_format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = 1;
		texture->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = a_format;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		texture->CreateUAV(uav);
		return texture;
	}

	// A cube map whose first mip is written and the others may be generated
	std::unique_ptr<Texture2D> MakeCube(uint a_side, uint a_mips, const char* a_name)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = a_side;
		desc.MipLevels = a_mips;
		desc.ArraySize = kCubeFaces;
		desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
		desc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS;
		auto texture = std::make_unique<Texture2D>(desc, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = desc.Format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
		srv.TextureCube.MipLevels = a_mips;
		texture->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = desc.Format;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uav.Texture2DArray.ArraySize = kCubeFaces;
		texture->CreateUAV(uav);
		return texture;
	}

	winrt::com_ptr<ID3D11Buffer> MakeReadback(uint a_bytes, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_bytes;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		winrt::com_ptr<ID3D11Buffer> buffer;
		DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, buffer.put()));
		Util::SetResourceName(buffer.get(), "%s", a_name);
		return buffer;
	}

	void CopyBuffer(ID3D11Buffer* a_to, ID3D11UnorderedAccessView* a_from)
	{
		winrt::com_ptr<ID3D11Resource> resource;
		a_from->GetResource(resource.put());
		globals::d3d::context->CopyResource(a_to, resource.get());
	}

	// Reads and outputs from slot 0. All outputs are let go first, as what was written is often read next
	void Bind(std::initializer_list<ID3D11ShaderResourceView*> a_views, std::initializer_list<ID3D11UnorderedAccessView*> a_outputs)
	{
		auto* context = globals::d3d::context;
		std::array<ID3D11UnorderedAccessView*, kMaxOutputs> outputs{};
		context->CSSetUnorderedAccessViews(0, kMaxOutputs, outputs.data(), nullptr);
		if (a_views.size())
			context->CSSetShaderResources(0, static_cast<UINT>(a_views.size()), a_views.begin());
		std::ranges::copy(a_outputs, outputs.begin());
		context->CSSetUnorderedAccessViews(0, kMaxOutputs, outputs.data(), nullptr);
	}

	void ReleaseViews()
	{
		std::array<ID3D11ShaderResourceView*, kSceneViews> views{};
		globals::d3d::context->CSSetShaderResources(0, kSceneViews, views.data());
	}

	void BindSharedConstants()
	{
		ID3D11Buffer* shared[]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
		globals::d3d::context->CSSetConstantBuffers(5, ARRAYSIZE(shared), shared);
	}

	/// Where the shaders of Physical Sky look for them
	void BindSunShades(ID3D11ShaderResourceView* a_air, ID3D11ShaderResourceView* a_cloudMean, ID3D11ShaderResourceView* a_clouds)
	{
		auto* context = globals::d3d::context;
		context->CSSetShaderResources(54, 1, &a_air);
		context->CSSetShaderResources(69, 1, &a_cloudMean);
		context->CSSetShaderResources(112, 1, &a_clouds);
	}
}

void RTGI::DrawSettings()
{
	const auto tooltip = [](const char* a_text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_text);
	};
	ImGui::SliderFloat(T(TKEY("sky_intensity"), "Reflected Sky"), &settings.SkyIntensity, 0.0f, 4.0f, "%.2f");
	tooltip(T(TKEY("sky_intensity_tooltip"), "Brightness of the sky in reflections."));
	ImGui::Checkbox(T(TKEY("multi_bounce"), "Multiple Bounces"), &settings.MultiBounce);
	tooltip(T(TKEY("multi_bounce_tooltip"), "Light goes on bouncing between surfaces. Costs little."));
	ImGui::Checkbox(T(TKEY("ambient_occlusion"), "Ambient Occlusion"), &settings.AmbientOcclusion);
	tooltip(T(TKEY("ambient_occlusion_tooltip"), "Contact shadows in corners and creases finer than the probe spacing. They also softly shade every light, with or without shadows of its own."));

	ImGui::SeparatorText(T(TKEY("quality"), "Quality"));
	ImGui::SliderFloat(T(TKEY("update_time"), "Update Time"), &settings.UpdateTime, 0.25f, 4.0f, "%.2f s");
	tooltip(T(TKEY("update_time_tooltip"), "How long the probes in view take to trace all their rays anew: 32 frames at least. Those out of view take longer. Higher values cost less, but the light follows a change later."));
	ImGui::SliderFloat(T(TKEY("probe_spacing"), "Probe Spacing"), &settings.ProbeSpacing, 0.5f, 4.0f, "%.2f m");
	tooltip(T(TKEY("probe_spacing_tooltip"), "Distance between the probes nearest the camera. Each further cascade doubles it. Lower values show more detail over a shorter range."));
	ImGui::SliderFloat(T(TKEY("hysteresis"), "Hysteresis"), &settings.Hysteresis, 0.0f, 0.99f, "%.3f");
	tooltip(T(TKEY("hysteresis_tooltip"), "Share of its past light a probe keeps each frame. Higher values are steadier but slower to react."));
	ImGui::SliderFloat(T(TKEY("normal_bias"), "Normal Bias"), &settings.NormalBias, 0.0f, 1.0f, "%.2f m");
	tooltip(T(TKEY("normal_bias_tooltip"), "Moves the point that gathers the probes off its surface. Raise it if surfaces show dark patches."));
	ImGui::SliderFloat(T(TKEY("view_bias"), "View Bias"), &settings.ViewBias, 0.0f, 2.0f, "%.2f m");
	tooltip(T(TKEY("view_bias_tooltip"), "Moves the point that gathers the probes towards the camera."));
	ImGui::SliderFloat(T(TKEY("surface_distance"), "Probe Surface Distance"), &settings.SurfaceDistance, 0.0f, 0.5f, "%.2f m");
	tooltip(T(TKEY("surface_distance_tooltip"), "Probes closer than this to a surface move away from it."));
}

void RTGI::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	const std::array<const char*, kDebugViews> views{
		T(TKEY("debug_view_off"), "Off"),
		T(TKEY("debug_view_meshes"), "Traced Scene: Meshes"),
		T(TKEY("debug_view_albedo"), "Traced Scene: Colour"),
		T(TKEY("debug_view_normals"), "Traced Scene: Normals"),
		T(TKEY("debug_view_lighting"), "Traced Scene: Lighting"),
		T(TKEY("debug_view_cost"), "Traced Scene: Ray Cost"),
		T(TKEY("debug_view_match"), "Traced Scene: Match With Screen"),
		T(TKEY("debug_view_irradiance"), "Gathered Light"),
		T(TKEY("debug_view_probes"), "Probes: Light"),
		T(TKEY("debug_view_states"), "Probes: State"),
		T(TKEY("debug_view_screen_colour"), "Screen: Colour"),
		T(TKEY("debug_view_occlusion"), "Screen: Ambient Occlusion"),
		T(TKEY("debug_view_reflection"), "Gathered Reflections"),
	};
	int view = static_cast<int>(std::min(settings.DebugView, kDebugViews - 1));
	if (ImGui::Combo(T(TKEY("debug_view"), "Debug View"), &view, views.data(), static_cast<int>(views.size())))
		settings.DebugView = static_cast<uint>(view);
	if (settings.DebugView >= kDebugProbes && settings.DebugView < kDebugScreenColor) {
		const uint lowest = 0, highest = kCascades;
		ImGui::SliderScalar(T(TKEY("debug_cascade"), "Probe Cascade"), ImGuiDataType_U32, &settings.DebugCascade, &lowest, &highest, settings.DebugCascade >= kCascades ? T(TKEY("debug_cascade_all"), "All") : "%u");
	}
	ImGui::Checkbox(T(TKEY("log_statistics"), "Log Statistics"), &settings.LogStatistics);
	if (!tracker)
		return;
	const auto& s = tracker->GetStatistics();
	const auto line = [](const char* a_label, const std::string& a_value) { ImGui::Text("%s: %s", a_label, a_value.c_str()); };
	line(T(TKEY("stat_instances"), "Objects (moving)"), std::format("{} ({})", s.placed, s.moving));
	line(T(TKEY("stat_meshes"), "Meshes"), std::format("{}", s.meshes));
	line(T(TKEY("stat_triangles"), "Triangles"), std::format("{}", s.triangles));
	line(T(TKEY("stat_pending"), "Waiting to be built"), std::format("{}", s.pendingMeshes));
	line(T(TKEY("stat_memory"), "Memory"), std::format("{} MB", s.bytes >> 20));
	line(T(TKEY("stat_cpu"), "Scene tracking (peak)"), std::format("{:.2f} ms ({:.2f} ms)", s.cpuMs, s.cpuPeakMs));
	line(T(TKEY("stat_probes"), "Probes at rest"), std::format("{} / {}", inactiveCount, kProbes));
}

#undef I18N_KEY_PREFIX

void RTGI::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.UpdateTime = std::clamp(settings.UpdateTime, 0.25f, 4.0f);
	settings.ProbeSpacing = std::clamp(settings.ProbeSpacing, 0.5f, 4.0f);
	settings.Hysteresis = std::clamp(settings.Hysteresis, 0.0f, 0.99f);
}

void RTGI::SaveSettings(json& o_json)
{
	o_json = settings;
}

void RTGI::RestoreDefaultSettings()
{
	settings = {};
}

std::vector<std::pair<std::string_view, std::string_view>> RTGI::GetShaderDefineOptions()
{
	return { { "ENABLESSR", "" } };  // Water also reflects what is on screen
}

void RTGI::PostPostLoad()
{
	RTGIScene::SceneTracker::InstallHooks();
}

void RTGI::GameReset()
{
	resetRequested = true;
}

void RTGI::Reset()
{
	if (tracker)
		tracker->EndFrame(globals::state->isLoadingMenuOpen);
}

void RTGI::CreatePackedDepth(uint a_width, uint a_height)
{
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = a_width;
	desc.Height = a_height;
	desc.MipLevels = std::clamp(static_cast<uint>(std::bit_width(a_height / 64)), 1u, static_cast<uint>(packedDepthMips.size()));
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R32_TYPELESS;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	packedDepth = std::make_unique<Texture2D>(desc, "RTGI::PackedDepth");
	D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32_FLOAT;
	srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srv.Texture2D.MipLevels = desc.MipLevels;
	packedDepth->CreateSRV(srv);
	for (uint mip = 0; mip < desc.MipLevels; ++mip) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R32_UINT;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		uav.Texture2D.MipSlice = mip;
		DX::ThrowIfFailed(globals::d3d::device->CreateUnorderedAccessView(packedDepth->resource.get(), &uav, packedDepthMips[mip].put()));
		Util::SetResourceName(packedDepthMips[mip].get(), "RTGI::PackedDepth Mip%u UAV", mip);
	}
}

void RTGI::SetupResources()
{
	auto* device = globals::d3d::device;
	D3D11_SAMPLER_DESC sampler{};
	sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampler.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(device->CreateSamplerState(&sampler, clampSampler.put()));
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	DX::ThrowIfFailed(device->CreateSamplerState(&sampler, wrapSampler.put()));
	sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
	DX::ThrowIfFailed(device->CreateSamplerState(&sampler, borderSampler.put()));

	constantBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Constants>(), "RTGI::CB");
	traceListBuffer = MakeBuffer<TraceEntry>(kProbes, "RTGI::TraceList", true);
	resetListBuffer = MakeBuffer<uint>(kProbes, "RTGI::ResetList", true);
	forwardGrid = MakeBuffer<ForwardGrid>(1, "RTGI::ForwardGrid", true);
	rays = MakeBuffer<DirectX::XMUINT2>(kProbes * kRaysPerProbe, "RTGI::Rays");
	previousRays = MakeBuffer<DirectX::XMUINT2>(kProbes * kSliceRays, "RTGI::PreviousRays");
	probeInfo = MakeBuffer<uint>(kProbes, "RTGI::ProbeInfo");
	probeData = MakeBuffer<float4>(kProbes, "RTGI::ProbeData");
	probeVariability = MakeBuffer<float>(kProbes, "RTGI::ProbeVariability");
	events = MakeBuffer<uint>(kMaxEvents + 1, "RTGI::Events");
	probeUse = MakeBuffer<uint>(kProbes, "RTGI::ProbeUse");
	debugCounts = MakeBuffer<uint>(static_cast<uint>(matchCounts.size()), "RTGI::DebugCounts");
	for (uint i = 0; i < kReadbacks; ++i) {
		useReadbacks[i] = MakeReadback(kProbes * sizeof(uint), "RTGI::UseReadback");
		eventReadbacks[i] = MakeReadback((kMaxEvents + 1) * sizeof(uint), "RTGI::EventReadback");
		countReadbacks[i] = MakeReadback(static_cast<uint>(sizeof(matchCounts)), "RTGI::CountReadback");
	}

	constexpr uint tilesX = kProbesXY * kProbesXY, tilesY = kProbesZ * kCascades;
	irradianceAtlas = MakeTexture(tilesX * kIrradianceTile, tilesY * kIrradianceTile, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::IrradianceAtlas");
	irradianceSum = MakeTexture(tilesX * kIrradianceTile, tilesY * kIrradianceTile, DXGI_FORMAT_R32G32B32A32_FLOAT, "RTGI::IrradianceSum");
	broadAtlas = MakeTexture(tilesX * kIrradianceTile, tilesY * kIrradianceTile, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::BroadAtlas");
	broadSum = MakeTexture(tilesX * kIrradianceTile, tilesY * kIrradianceTile, DXGI_FORMAT_R32G32B32A32_FLOAT, "RTGI::BroadSum");
	distanceAtlas = MakeTexture(tilesX * kDistanceTile, tilesY * kDistanceTile, DXGI_FORMAT_R16G16_FLOAT, "RTGI::DistanceAtlas");
	distanceSum = MakeTexture(tilesX * kDistanceTile, tilesY * kDistanceTile, DXGI_FORMAT_R32G32B32A32_FLOAT, "RTGI::DistanceSum");
	radianceAtlas = MakeTexture(tilesX * kRadianceTile, tilesY * kRadianceTile, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::RadianceAtlas");
	radianceSum = MakeTexture(tilesX * kRadianceTile, tilesY * kRadianceTile, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::RadianceSum");
	radianceWeights = MakeTexture(tilesX * kRadianceTile, tilesY * kRadianceTile, DXGI_FORMAT_R16_FLOAT, "RTGI::RadianceWeights");

	const uint width = globals::game::graphicsState->screenWidth, height = globals::game::graphicsState->screenHeight;
	irradianceTexture = MakeTexture(width, height, DXGI_FORMAT_R11G11B10_FLOAT, "RTGI::Irradiance");
	rawOcclusionTexture = MakeTexture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, "RTGI::RawOcclusion");
	occlusionTexture = MakeTexture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, "RTGI::Occlusion");
	CreatePackedDepth(width, height);
	DX::ThrowIfFailed(DirectX::CreateDDSTextureFromFile(device, L"Data\\Shaders\\RTGI\\CORTAO\\OccluderLookup.dds", nullptr, occluderTable.put()));
	Util::SetResourceName(occluderTable.get(), "RTGI::OccluderLookup SRV");
	const uint blocks = DivideRoundUp(width, kBlock) * DivideRoundUp(height, kBlock);
	blockPixels = MakeBuffer<uint>(blocks * 2, "RTGI::BlockPixels");
	blockSamples = MakeBuffer<float4>(blocks * 4, "RTGI::BlockSamples");
	missedPixels = MakeBuffer<uint>(width * height, "RTGI::MissedPixels");

	D3D11_BUFFER_DESC arguments{};
	arguments.ByteWidth = kMissedArguments * sizeof(uint);
	arguments.Usage = D3D11_USAGE_DEFAULT;
	arguments.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	arguments.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
	missedArguments = std::make_unique<Buffer>(arguments, nullptr, "RTGI::MissedArguments");
	D3D11_SHADER_RESOURCE_VIEW_DESC argumentsSrv{};
	argumentsSrv.Format = DXGI_FORMAT_R32_UINT;
	argumentsSrv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	argumentsSrv.Buffer.NumElements = kMissedArguments;
	missedArguments->CreateSRV(argumentsSrv);
	D3D11_UNORDERED_ACCESS_VIEW_DESC argumentsUav{};
	argumentsUav.Format = DXGI_FORMAT_R32_UINT;
	argumentsUav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	argumentsUav.Buffer.NumElements = kMissedArguments;
	missedArguments->CreateUAV(argumentsUav);

	// The game's sky with a full chain of mips: a ray stands for a patch of it, not a point
	auto& reflections = globals::game::renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	D3D11_TEXTURE2D_DESC sky{};
	REX::W32::AsReal(reflections.texture)->GetDesc(&sky);
	D3D11_SHADER_RESOURCE_VIEW_DESC skySrv{};
	REX::W32::AsReal(reflections.SRV)->GetDesc(&skySrv);
	sky.MipLevels = 0;
	sky.Usage = D3D11_USAGE_DEFAULT;
	sky.CPUAccessFlags = 0;
	sky.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	sky.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS;
	skyTexture = std::make_unique<Texture2D>(sky, "RTGI::Sky");
	skySrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
	skySrv.TextureCube.MostDetailedMip = 0;
	skySrv.TextureCube.MipLevels = static_cast<UINT>(-1);
	skyTexture->CreateSRV(skySrv);

	filteredSky = MakeCube(sky.Width, kCubeMips, "RTGI::FilteredSky");
	surroundingsTexture = MakeCube(kSurroundingsSide, kCubeMips, "RTGI::Surroundings");
	for (uint mip = 0; mip < kCubeMips; ++mip) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uav.Texture2DArray.MipSlice = mip;
		uav.Texture2DArray.ArraySize = kCubeFaces;
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(filteredSky->resource.get(), &uav, filteredSkyMips[mip].put()));
		Util::SetResourceName(filteredSkyMips[mip].get(), "RTGI::FilteredSky Mip%u UAV", mip);
	}

	probes.resize(kProbes);
	// Spread out, so every frame has as many slices due
	for (uint probe = 0; probe < kProbes; ++probe)
		probes[probe].due = std::fmod(static_cast<float>(probe) * std::numbers::phi_v<float>, 1.0f);
	tracker = std::make_unique<RTGIScene::SceneTracker>();
}

void RTGI::DataLoaded()
{
	// The colour pipeline the kernels are compiled for is only chosen once every feature has its resources
	for (uint kernel = 0; kernel < kKernelCount; ++kernel)
		GetShader(static_cast<Kernel>(kernel));
}

void RTGI::ClearShaderCache()
{
	for (auto& shader : shaders)
		shader = nullptr;
	// The colour pipeline is part of what the shaders are compiled for
	if (tracker)
		tracker->ForgetColors();
	// And so is the light the probes hold
	restartProbes = true;
}

ID3D11ComputeShader* RTGI::GetShader(Kernel a_kernel)
{
	static constexpr std::array<const wchar_t*, kKernelCount> kPaths{
		L"Data\\Shaders\\RTGI\\BakeColorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\BakeColorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\BakeCoverageCS.hlsl",
		L"Data\\Shaders\\RTGI\\ResetProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\TraceProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlendIrradianceCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlendDistanceCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlendRadianceCS.hlsl",
		L"Data\\Shaders\\RTGI\\PlaceProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\FilterSkyCS.hlsl",
		L"Data\\Shaders\\RTGI\\SurroundingsCS.hlsl",
		L"Data\\Shaders\\RTGI\\SelectBlocksCS.hlsl",
		L"Data\\Shaders\\RTGI\\GatherBlocksCS.hlsl",
		L"Data\\Shaders\\RTGI\\UpscaleCS.hlsl",
		L"Data\\Shaders\\RTGI\\GatherMissedCS.hlsl",
		L"Data\\Shaders\\RTGI\\OcclusionPrepassCS.hlsl",
		L"Data\\Shaders\\RTGI\\OcclusionCS.hlsl",
		L"Data\\Shaders\\RTGI\\OcclusionFilterCS.hlsl",
		L"Data\\Shaders\\RTGI\\DebugCS.hlsl",
	};
	auto& shader = shaders[a_kernel];
	if (!shader) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (a_kernel == kBakeLandscape)
			defines.push_back({ "LANDSCAPE", "" });
		if (globals::features::ibl.loaded)
			defines.push_back({ "IBL", "" });
		if (globals::features::terrainShadows.loaded)
			defines.push_back({ "TERRAIN_SHADOWS", "" });
		if (globals::features::cloudShadows.loaded)
			defines.push_back({ "CLOUD_SHADOWS", "" });
		if (globals::features::physicalSky.loaded)
			defines.push_back({ "PHYSICAL_SKY", "" });
		shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(kPaths[a_kernel], defines, "cs_5_0")));
	}
	return shader.get();
}

float RTGI::CascadeSpacing(uint a_cascade) const
{
	return settings.ProbeSpacing * kUnitsPerMetre * static_cast<float>(1u << a_cascade);
}

void RTGI::Queue(uint a_probe)
{
	if (!probes[a_probe].pending) {
		probes[a_probe].pending = true;
		pending.push_back(a_probe);
	}
}

void RTGI::ReadEvents()
{
	// What the GPU said a few frames ago: probes that moved or whose light changed, and those now at rest or awake
	eventCount = 0;
	const auto slot = scheduleFrame % kReadbacks;
	if (!eventFrames[slot])
		return;
	auto* context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(context->Map(eventReadbacks[slot].get(), 0, D3D11_MAP_READ, 0, &mapped)))
		return;
	const auto* data = static_cast<const uint*>(mapped.pData);
	eventCount = std::min(data[0], kMaxEvents);
	for (uint i = 0; i < eventCount; ++i) {
		const uint probe = data[i + 1] & 0xFFFFFF;
		const uint event = data[i + 1] >> 24;
		// What it says of a probe that has started again since is about another place
		if (probe >= kProbes || eventFrames[slot] < probes[probe].resetAt)
			continue;
		if (event == kEventInactive || event == kEventActive)
			probes[probe].inactive = event == kEventInactive;
		if (event == kEventRetrace || event == kEventActive)
			Queue(probe);
	}
	context->Unmap(eventReadbacks[slot].get(), 0);
}

void RTGI::ReadUse()
{
	auto* context = globals::d3d::context;
	const auto slot = scheduleFrame % kReadbacks;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (scheduleFrame <= kReadbacks || FAILED(context->Map(useReadbacks[slot].get(), 0, D3D11_MAP_READ, 0, &mapped)))
		return;
	const auto* use = static_cast<const uint*>(mapped.pData);
	for (uint i = 0; i < kProbes; ++i)
		(use[i] & 1 ? probes[i].lightsAt : probes[i].seenAt) = use[i] >> 1;
	context->Unmap(useReadbacks[slot].get(), 0);
}

void RTGI::MoveCascades()
{
	const auto eye = Util::GetEyePosition();
	cascadeCenter = { eye.x, eye.y, eye.z };
	for (uint cascade = 0; cascade < kCascades; ++cascade) {
		// Centred to within half a cell: the window always reaches half its cells less one either side of the eye
		const float spacing = CascadeSpacing(cascade);
		const float half = 0.5f * spacing;
		const DirectX::XMINT3 base{ FloorDivide(eye.x + half, spacing) - kProbesXY / 2, FloorDivide(eye.y + half, spacing) - kProbesXY / 2, FloorDivide(eye.z + half, spacing) - kProbesZ / 2 };
		const auto old = cascadeBase[cascade];
		if (cascadesPlaced && base.x == old.x && base.y == old.y && base.z == old.z)
			continue;
		cascadeBase[cascade] = base;
		cascadeMovedAt[cascade] = slicesTraced;
		// A probe stays while the coordinate its place in the ring holds is still the same one
		const auto kept = [](int a_storage, int a_base, int a_old, int a_count) {
			const int world = a_base + ((a_storage - a_base) & (a_count - 1));
			return world >= a_old && world < a_old + a_count;
		};
		for (int z = 0; z < kProbesZ; ++z) {
			const bool keptZ = kept(z, base.z, old.z, kProbesZ);
			for (int y = 0; y < kProbesXY; ++y) {
				const bool keptY = kept(y, base.y, old.y, kProbesXY);
				for (int x = 0; x < kProbesXY; ++x) {
					if (cascadesPlaced && keptZ && keptY && kept(x, base.x, old.x, kProbesXY))
						continue;
					const uint probe = cascade * kProbesPerCascade + static_cast<uint>(x + kProbesXY * (y + kProbesXY * z));
					resetList.push_back(probe);
					probes[probe].inactive = false;
					probes[probe].resetAt = scheduleFrame;
					unlitCount += std::exchange(probes[probe].lit, false);
					Queue(probe);
				}
			}
		}
	}
	cascadesPlaced = true;
}

void RTGI::Schedule()
{
	traceList.clear();
	resetList.clear();
	++scheduleFrame;
	ReadEvents();

	// Rays that hit nothing were counted as sky, or not, by whether it showed
	const auto* sky = globals::game::sky;
	const bool hidden = sky && sky->flags.any(RE::Sky::Flags::kHideSky);
	const bool restart = restartProbes.exchange(false) || std::exchange(skyHidden, hidden) != hidden;
	if (tracker->TakeDiscontinuity() || restart || spacingInUse != settings.ProbeSpacing) {
		spacingInUse = settings.ProbeSpacing;
		cascadesPlaced = false;
		sceneSettled = false;
		firstLight = true;
	}
	MoveCascades();

	// What was traced while the place was read in missed what came after
	if (!sceneSettled && tracker->Settled()) {
		sceneSettled = true;
		for (uint probe = 0; probe < kProbes; ++probe)
			Queue(probe);
	}
	if (!sceneSettled || pending.size() > kProbes / 2)
		arriving = true;
	else if (pending.empty())
		arriving = false;
	constexpr uint stride = kRaysPerProbe / kSliceRays;

	// New probes first, the finest cascade first, as many as the budget takes
	const auto cascadeOf = [](uint a_probe) { return a_probe / kProbesPerCascade; };
	const uint count = static_cast<uint>(pending.size());
	fullCount = std::min(count, kFirstBudget * (arriving ? kArrivalBudget : 1) / kFirstRays);
	if (count > fullCount)
		std::ranges::stable_sort(pending, {}, cascadeOf);
	for (uint i = 0; i < fullCount; ++i) {
		auto& probe = probes[pending[i]];
		// In step with the others where it can be, as probes of the same cycle look the same ways
		const uint cycle = std::max(probe.traces / stride + 1, static_cast<uint>(slicesTraced / stride));
		probe.traces = (cycle + 1) * stride;
		unlitCount -= !std::exchange(probe.lit, true);
		traceList.push_back({ pending[i], cycle });
	}

	firstLight = firstLight && unlitCount;

	// Then the others a slice at a time, as often as brings each round in the update time
	constexpr float kLongestFrame = 0.1f, kSmoothing = 0.05f;
	frameTime = std::lerp(frameTime, std::clamp(RE::BSTimer::GetSingleton()->realTimeDelta, 0.0f, kLongestFrame), kSmoothing);
	const float share = std::min(static_cast<float>(stride) * frameTime / settings.UpdateTime, 1.0f);
	slicesTraced += share;
	sliceCount = 0;
	inactiveCount = 0;
	// Those neither on the screen nor lighting what is take their turns less often: something may yet need them
	ReadUse();
	const auto litFrames = static_cast<std::uint64_t>(kSeenFrames + 1.25f * settings.UpdateTime / std::max(frameTime, 1e-3f));
	seenCount = litCount = 0;
	for (uint index = 0; index < kProbes; ++index) {
		auto& probe = probes[index];
		inactiveCount += probe.inactive;
		// Those at rest only until each has had a whole round since their cascade moved: what it brought near them is then judged again
		if (probe.pending || (probe.inactive && slicesTraced - cascadeMovedAt[cascadeOf(index)] >= 2.0 * stride / kOffscreenRate))
			continue;
		const bool seen = scheduleFrame < std::max(probe.seenAt + kSeenFrames, probe.resetAt + kUnknownFrames), lights = scheduleFrame < probe.lightsAt + litFrames;
		seenCount += seen;
		litCount += lights && !seen;
		probe.due += seen ? share : share * (lights ? kLightingRate : kOffscreenRate);
		if (probe.due < 1.0f)
			continue;
		probe.due -= 1.0f;
		traceList.push_back({ index | (probe.traces % stride) << 24, probe.traces / stride });
		++probe.traces;
		++sliceCount;
	}
	for (uint i = 0; i < fullCount; ++i)
		probes[pending[i]].pending = false;
	pending.erase(pending.begin(), pending.begin() + fullCount);
}

void RTGI::UpdateSky()
{
	auto* context = globals::d3d::context;
	auto& reflections = globals::game::renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	auto* source = REX::W32::AsReal(reflections.texture);
	D3D11_TEXTURE2D_DESC from{}, to{};
	source->GetDesc(&from);
	skyTexture->resource->GetDesc(&to);
	for (UINT face = 0; face < kCubeFaces; ++face)
		context->CopySubresourceRegion(skyTexture->resource.get(), D3D11CalcSubresource(0, face, to.MipLevels), 0, 0, 0, source, D3D11CalcSubresource(0, face, from.MipLevels), nullptr);
	context->GenerateMips(skyTexture->srv.get());
}

void RTGI::UpdateConstants()
{
	const auto& screen = *globals::game::graphicsState;
	const auto size = Util::ConvertToDynamic({ static_cast<float>(screen.screenWidth), static_cast<float>(screen.screenHeight) }, true);
	const auto& lights = globals::features::lightLimitFix;
	Constants data{};
	for (uint cascade = 0; cascade < kCascades; ++cascade) {
		data.cascadeOrigin[cascade] = { cascadeCenter.x, cascadeCenter.y, cascadeCenter.z, CascadeSpacing(cascade) };
		data.cascadeBase[cascade] = { cascadeBase[cascade].x, cascadeBase[cascade].y, cascadeBase[cascade].z, 0 };
	}
	data.probeCounts = { kProbesXY, kProbesXY, kProbesZ, static_cast<int>(kProbesPerCascade) };
	data.cascadeCount = kCascades;
	data.fullCount = fullCount;
	data.sliceCount = sliceCount;
	data.sliceRays = kSliceRays;
	data.sliceStride = kRaysPerProbe / kSliceRays;
	data.lightCount = lights.loaded && lights.lights ? lights.lightCount : 0;
	data.dimensions = { static_cast<uint>(std::ceil(size.x)), static_cast<uint>(std::ceil(size.y)) };
	data.blocksX = DivideRoundUp(data.dimensions.x, kBlock);
	data.hysteresis = settings.Hysteresis;
	data.distanceSharpness = 50.0f;
	data.normalBias = settings.NormalBias * kUnitsPerMetre;
	data.viewBias = settings.ViewBias * kUnitsPerMetre;
	data.minFrontfaceDistance = settings.SurfaceDistance * kUnitsPerMetre;
	data.brightnessThreshold = 1.0f;
	data.variabilityThreshold = 0.4f;
	data.variabilityScale = 0.5f;
	data.variabilityRate = 0.5f;
	data.skyScale = settings.SkyIntensity;
	data.multiBounce = settings.MultiBounce;
	data.frame = static_cast<uint>(scheduleFrame);
	data.debugView = settings.DebugView;
	data.debugCascade = settings.DebugCascade;
	std::tie(data.glowRoot, data.firstGlow) = tracker->Glow();
	const auto rain = RE::Precipitation::GetDirection();
	data.rainSource = { -rain.x, -rain.y, -rain.z };
	// None has fallen yet, or it is no direction that rain comes from
	if (!(data.rainSource.z > 0.0f))
		data.rainSource = { 0.0f, 0.0f, 1.0f };
	data.rainSource.Normalize();
	constantBuffer->Update(data);
}

void RTGI::BindFrame()
{
	auto* context = globals::d3d::context;
	ID3D11Buffer* constants = constantBuffer->CB();
	context->CSSetConstantBuffers(0, 1, &constants);
	BindSharedConstants();
	ID3D11Buffer* camera = worldCamera.get();
	context->CSSetConstantBuffers(12, 1, &camera);
	ID3D11SamplerState* samplers[]{ clampSampler.get(), borderSampler.get() };
	context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);

	const auto scene = tracker->Views();
	const auto& lights = globals::features::lightLimitFix;
	const auto& ibl = globals::features::ibl;
	const std::array<ID3D11ShaderResourceView*, kSceneViews> views{
		scene[0], scene[1], scene[2], scene[3], scene[4],
		irradianceAtlas->srv.get(), distanceAtlas->srv.get(), probeInfo->SRV(), probeData->SRV(),
		lights.loaded && lights.lights ? lights.lights->srv.get() : nullptr,
		skyTexture->srv.get(),
		traceListBuffer->SRV(),
		Util::GetCurrentSceneDepthSRV(false),
		REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS].SRV),
		irradianceTexture->srv.get(),
		REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[ALBEDO].SRV),
		REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[MASKS2].SRV),
		occlusionTexture->srv.get(),
		radianceAtlas->srv.get(),
		filteredSky->srv.get(),
		ibl.loaded ? ibl.envIBLTexture->srv.get() : nullptr,
		ibl.loaded ? ibl.skyIBLTexture->srv.get() : nullptr,
		broadAtlas->srv.get(),
		scene[5]
	};
	context->CSSetShaderResources(0, kSceneViews, views.data());

	// What shades the sun
	const auto view = [](const auto& a_texture) { return a_texture ? a_texture->srv.get() : nullptr; };
	const auto& physicalSky = globals::features::physicalSky;
	BindSunShades(view(physicalSky.texDirLightTr), view(physicalSky.texCloudShadowMean), view(physicalSky.texShadowVolume));
	auto* terrain = view(globals::features::terrainShadows.texShadowHeight);
	context->CSSetShaderResources(60, 1, &terrain);
	if (globals::features::cloudShadows.loaded)
		globals::features::cloudShadows.BindOcclusion();
}

void RTGI::Unbind()
{
	auto* context = globals::d3d::context;
	Bind({}, {});
	ReleaseViews();
	BindSunShades(nullptr, nullptr, nullptr);
	ID3D11SamplerState* samplers[2]{};
	context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);
	ID3D11Buffer* constants = nullptr;
	context->CSSetConstantBuffers(0, 1, &constants);
	context->CSSetShader(nullptr, nullptr, 0);
}

void RTGI::Run(Kernel a_kernel, const char* a_name, uint a_x, uint a_y, uint a_z)
{
	auto* shader = GetShader(a_kernel);
	if (!shader || !a_x || !a_y)
		return;
	auto* context = globals::d3d::context;
	context->CSSetShader(shader, nullptr, 0);
	globals::profiler->BeginPass(a_name);
	context->Dispatch(a_x, a_y, a_z);
	globals::profiler->EndPass();
}

void RTGI::RunIndirect(Kernel a_kernel, const char* a_name, ID3D11Buffer* a_arguments)
{
	auto* shader = GetShader(a_kernel);
	if (!shader)
		return;
	auto* context = globals::d3d::context;
	context->CSSetShader(shader, nullptr, 0);
	globals::profiler->BeginPass(a_name);
	context->DispatchIndirect(a_arguments, 0);
	globals::profiler->EndPass();
}

void RTGI::UpdateProbes()
{
	auto* context = globals::d3d::context;
	const uint zero[4]{};
	context->ClearUnorderedAccessViewUint(events->UAV(), zero);

	ID3D11Buffer* constants = constantBuffer->CB();
	context->CSSetConstantBuffers(0, 1, &constants);
	if (!resetList.empty()) {
		resetListBuffer->UpdatePartial(resetList.data(), resetList.size() * sizeof(uint));
		Bind({ resetListBuffer->SRV() }, { rays->UAV(), probeInfo->UAV(), probeData->UAV(), probeVariability->UAV() });
		Run(kReset, "RTGI::ResetProbes", static_cast<uint>(resetList.size()));
	}
	if (const uint entries = fullCount + sliceCount) {
		traceListBuffer->UpdatePartial(traceList.data(), traceList.size() * sizeof(TraceEntry));
		Bind({}, { rays->UAV(), previousRays->UAV(), probeUse->UAV() });
		BindFrame();
		constexpr uint kTraceGroup = 64, kPlaceGroup = 16;
		Run(kTrace, "RTGI::TraceProbes", DivideRoundUp(fullCount * kFirstRays + sliceCount * kSliceRays, kTraceGroup));

		Bind({}, {});
		ReleaseViews();
		Bind({ traceListBuffer->SRV(), rays->SRV(), previousRays->SRV() },
			{ irradianceAtlas->uav.get(), irradianceSum->uav.get(), probeInfo->UAV(), probeData->UAV(), probeVariability->UAV(), events->UAV(), broadAtlas->uav.get(), broadSum->uav.get() });
		Run(kBlendIrradiance, "RTGI::BlendIrradiance", entries);
		Bind({ traceListBuffer->SRV(), rays->SRV(), previousRays->SRV(), probeInfo->SRV() },
			{ distanceAtlas->uav.get(), distanceSum->uav.get() });
		Run(kBlendDistance, "RTGI::BlendDistance", entries);
		Bind({ traceListBuffer->SRV(), rays->SRV(), previousRays->SRV(), probeInfo->SRV() },
			{ radianceAtlas->uav.get(), radianceSum->uav.get(), radianceWeights->uav.get() });
		Run(kBlendRadiance, "RTGI::BlendRadiance", entries);
		Bind({ traceListBuffer->SRV(), rays->SRV(), nullptr, nullptr }, { probeInfo->UAV(), probeData->UAV(), events->UAV() });
		Run(kPlace, "RTGI::PlaceProbes", DivideRoundUp(entries, kPlaceGroup));
	}
	Bind({}, {});
	const auto slot = scheduleFrame % kReadbacks;
	CopyBuffer(eventReadbacks[slot].get(), events->UAV());
	eventFrames[slot] = scheduleFrame;
}

void RTGI::UpdateCubes()
{
	auto* context = globals::d3d::context;
	BindFrame();
	ID3D11ShaderResourceView* none = nullptr;
	context->CSSetShaderResources(kFilteredSkyView, 1, &none);
	constexpr uint kGroup = 8;
	D3D11_TEXTURE2D_DESC sky{};
	filteredSky->resource->GetDesc(&sky);
	if (auto* shader = GetShader(kFilterSky)) {
		context->CSSetShader(shader, nullptr, 0);
		globals::profiler->BeginPass("RTGI::FilterSky");
		// The sky changes slowly: a mip a frame, unless the place is new
		for (uint mip = 0; mip < kCubeMips; ++mip) {
			if (!arriving && scheduleFrame % kCubeMips != mip)
				continue;
			const uint groups = DivideRoundUp(std::max(sky.Width >> mip, 1u), kGroup);
			Bind({}, { filteredSkyMips[mip].get() });
			context->Dispatch(groups, groups, kCubeFaces);
		}
		globals::profiler->EndPass();
	}
	Bind({}, { surroundingsTexture->uav.get() });
	Run(kSurroundings, "RTGI::Surroundings", kSurroundingsSide / kGroup, kSurroundingsSide / kGroup, kCubeFaces);
	Bind({}, {});
	context->GenerateMips(surroundingsTexture->srv.get());
}

void RTGI::GatherScreen()
{
	auto* context = globals::d3d::context;
	BindFrame();
	ID3D11ShaderResourceView* none = nullptr;
	context->CSSetShaderResources(kIrradianceView, 1, &none);
	const auto size = Util::GetScreenDispatchCount(true);
	constexpr uint kGatherGroup = 64;
	Bind({ none }, { blockPixels->UAV(), probeUse->UAV() });
	Run(kSelectBlocks, "RTGI::SelectBlocks", size.x, size.y);
	CopyBuffer(useReadbacks[scheduleFrame % kReadbacks].get(), probeUse->UAV());
	Bind({ blockPixels->SRV() }, { blockSamples->UAV() });
	Run(kGatherBlocks, "RTGI::GatherBlocks", DivideRoundUp(size.x * size.y * 2, kGatherGroup));
	constexpr std::array<uint, kMissedArguments> kNoneMissed{ 0, 1, 1, 0 };
	context->UpdateSubresource(missedArguments->resource.get(), 0, nullptr, kNoneMissed.data(), 0, 0);
	Bind({ blockSamples->SRV() }, { irradianceTexture->uav.get(), missedArguments->uav.get(), missedPixels->UAV() });
	Run(kUpscale, "RTGI::Upscale", size.x, size.y);
	Bind({ missedPixels->SRV(), missedArguments->srv.get() }, { irradianceTexture->uav.get() });
	RunIndirect(kGatherMissed, "RTGI::GatherMissed", missedArguments->resource.get());
}

void RTGI::Prepass()
{
	UnbindForward();
	DrawOcclusion();
	// The probes are the last frame's, but what is drawn now is placed from where the camera is now
	const auto eye = Util::GetEyePosition();
	UpdateForward({ eye.x, eye.y, eye.z });
	BindForward();
}

void RTGI::DrawOcclusion()
{
	auto* context = globals::d3d::context;
	// The sky's pixels stay open
	const float open[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	context->ClearUnorderedAccessViewFloat(occlusionTexture->uav.get(), open);
	if (!settings.AmbientOcclusion)
		return;
	UpdateConstants();
	ID3D11Buffer* constants = constantBuffer->CB();
	context->CSSetConstantBuffers(0, 1, &constants);
	BindSharedConstants();
	ID3D11Buffer* camera = *globals::game::perFrame;
	context->CSSetConstantBuffers(12, 1, &camera);
	ID3D11SamplerState* samplers[]{ clampSampler.get(), borderSampler.get() };
	context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);
	auto* depth = Util::GetCurrentSceneDepthSRV(false);
	context->CSSetShaderResources(kDepthView, 1, &depth);
	ID3D11ShaderResourceView* none = nullptr;
	const auto size = Util::GetScreenDispatchCount(true);
	constexpr uint kGroupsMerged = 2;  // The groups of the two later passes cover twice the pixels each way
	const uint x = DivideRoundUp(size.x, kGroupsMerged), y = DivideRoundUp(size.y, kGroupsMerged);
	const auto& mips = packedDepthMips;
	Bind({ none, none }, { mips[0].get(), mips[1].get(), mips[2].get(), mips[3].get(), mips[4].get(), mips[5].get(), mips[6].get(), mips[7].get() });
	Run(kOcclusionPrepass, "RTGI::OcclusionPrepass", size.x, size.y);
	Bind({ packedDepth->srv.get(), occluderTable.get() }, { rawOcclusionTexture->uav.get() });
	Run(kOcclusion, "RTGI::Occlusion", x, y);
	Bind({ packedDepth->srv.get(), rawOcclusionTexture->srv.get() }, { occlusionTexture->uav.get() });
	Run(kOcclusionFilter, "RTGI::OcclusionFilter", x, y);
	Unbind();
}

void RTGI::KeepCamera()
{
	// Menus and the player's own model may load their cameras before the debug view is drawn
	ID3D11Buffer* source = *globals::game::perFrame;
	if (!worldCamera) {
		D3D11_BUFFER_DESC desc{};
		source->GetDesc(&desc);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.CPUAccessFlags = 0;
		DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, worldCamera.put()));
		Util::SetResourceName(worldCamera.get(), "RTGI::WorldCamera");
	}
	globals::d3d::context->CopyResource(worldCamera.get(), source);
}

void RTGI::BindForward()
{
	const std::array<ID3D11ShaderResourceView*, kForwardViews> views{ irradianceAtlas->srv.get(), distanceAtlas->srv.get(), probeInfo->SRV(), probeData->SRV() };
	const std::array<ID3D11ShaderResourceView*, 2> reflections{ radianceAtlas->srv.get(), surroundingsTexture->srv.get() };
	const std::array<ID3D11ShaderResourceView*, 2> farViews{ filteredSky->srv.get(), broadAtlas->srv.get() };
	auto* context = globals::d3d::context;
	context->PSSetShaderResources(kForwardView, kForwardViews, views.data());
	context->PSSetShaderResources(kForwardRadianceView, static_cast<UINT>(reflections.size()), reflections.data());
	context->PSSetShaderResources(kForwardSkyView, static_cast<UINT>(farViews.size()), farViews.data());
	auto* occlusion = occlusionTexture->srv.get();
	context->PSSetShaderResources(kForwardOcclusionView, 1, &occlusion);
	auto* grid = forwardGrid->SRV();
	context->PSSetShaderResources(kForwardGridView, 1, &grid);
}

void RTGI::UnbindForward()
{
	const std::array<ID3D11ShaderResourceView*, kForwardViews> views{};
	auto* context = globals::d3d::context;
	context->PSSetShaderResources(kForwardView, kForwardViews, views.data());
	context->PSSetShaderResources(kForwardRadianceView, 2, views.data());
	context->PSSetShaderResources(kForwardSkyView, 2, views.data());
	context->PSSetShaderResources(kForwardOcclusionView, 1, views.data());
	context->PSSetShaderResources(kForwardGridView, 1, views.data());
}

void RTGI::BindCompute(bool a_bind)
{
	std::array<ID3D11ShaderResourceView*, kForwardViews> views{};
	std::array<ID3D11ShaderResourceView*, 2> reflections{};
	std::array<ID3D11ShaderResourceView*, 2> farViews{};
	ID3D11ShaderResourceView* grid = nullptr;
	if (a_bind) {
		grid = forwardGrid->SRV();
		views = { irradianceAtlas->srv.get(), distanceAtlas->srv.get(), probeInfo->SRV(), probeData->SRV() };
		reflections = { radianceAtlas->srv.get(), surroundingsTexture->srv.get() };
		farViews = { filteredSky->srv.get(), broadAtlas->srv.get() };
	}
	auto* context = globals::d3d::context;
	context->CSSetShaderResources(kForwardView, kForwardViews, views.data());
	context->CSSetShaderResources(kForwardGridView, 1, &grid);
	context->CSSetShaderResources(kForwardRadianceView, static_cast<UINT>(reflections.size()), reflections.data());
	context->CSSetShaderResources(kForwardSkyView, static_cast<UINT>(farViews.size()), farViews.data());
}

void RTGI::UpdateForward(const float3& a_eye)
{
	ForwardGrid grid{};
	for (uint cascade = 0; cascade < kCascades; ++cascade) {
		grid.cascadeOrigin[cascade] = { a_eye.x, a_eye.y, a_eye.z, CascadeSpacing(cascade) };
		grid.cascadeBase[cascade] = { cascadeBase[cascade].x, cascadeBase[cascade].y, cascadeBase[cascade].z, 0 };
	}
	grid.probeCounts = { kProbesXY, kProbesXY, kProbesZ, static_cast<int>(kProbesPerCascade) };
	grid.cascadeCount = kCascades;
	grid.normalBias = settings.NormalBias * kUnitsPerMetre;
	grid.viewBias = settings.ViewBias * kUnitsPerMetre;
	// Far from where the cascades last were, the probes know nothing of what is drawn
	grid.ready = forwardReady && float3::Distance(a_eye, cascadeCenter) < kProbesXY / 4 * CascadeSpacing(0);
	forwardGrid->Update(&grid, sizeof(grid));
}

void RTGI::DrawIrradiance()
{
	ZoneScoped;
	UnbindForward();
	// The probes hold the occlusion the game's own effect would darken a second time
	if (const auto& ambientOcclusion = globals::game::imageSpaceManager->GetRuntimeData().BSImagespaceShaderISSAOBlurH)
		ambientOcclusion->enableSAO = false;
	if (resetRequested.exchange(false))
		tracker->Reset();
	BindSharedConstants();
	globals::profiler->BeginPass("RTGI::Scene");
	tracker->Update({ GetShader(kBake), GetShader(kBakeLandscape), GetShader(kBakeCoverage) }, { wrapSampler.get(), clampSampler.get() });
	globals::profiler->EndPass();
	if (tracker->Ready()) {
		KeepCamera();
		Schedule();
		UpdateSky();
		UpdateConstants();
		UpdateProbes();
		UpdateCubes();
		GatherScreen();
		Unbind();
	} else {
		const float black[4]{};
		globals::d3d::context->ClearUnorderedAccessViewFloat(irradianceTexture->uav.get(), black);
		// Fog and image based lighting would keep the light of the place before
		globals::d3d::context->ClearUnorderedAccessViewFloat(surroundingsTexture->uav.get(), black);
		globals::d3d::context->GenerateMips(surroundingsTexture->srv.get());
	}
	forwardReady = tracker->Ready() && !firstLight;
	UpdateForward(cascadeCenter);
	BindForward();
	if (settings.LogStatistics)
		LogStatistics();
}

void RTGI::DrawDebugView()
{
	if (!settings.DebugView || settings.DebugView >= kDebugViews || !tracker->Ready())
		return;
	auto* context = globals::d3d::context;
	// The scene's target may still be bound for drawing
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets;
	std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> bound{};
	winrt::com_ptr<ID3D11DepthStencilView> depth;
	context->OMGetRenderTargets(static_cast<UINT>(bound.size()), bound.data(), depth.put());
	for (std::size_t i = 0; i < bound.size(); ++i)
		targets[i].attach(bound[i]);
	context->OMSetRenderTargets(0, nullptr, nullptr);

	BindFrame();
	const uint zero[4]{};
	context->ClearUnorderedAccessViewUint(debugCounts->UAV(), zero);
	auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	ID3D11UnorderedAccessView* outputs[]{ REX::W32::AsReal(main.UAV), debugCounts->UAV() };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(outputs), outputs, nullptr);
	const auto size = Util::GetScreenDispatchCount(true);
	Run(kDebug, "RTGI::DebugView", size.x, size.y);
	Unbind();
	context->OMSetRenderTargets(static_cast<UINT>(bound.size()), bound.data(), depth.get());
	if (settings.DebugView != kDebugMatch)
		return;
	const auto slot = scheduleFrame % kReadbacks;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(context->Map(countReadbacks[slot].get(), 0, D3D11_MAP_READ, 0, &mapped))) {
		std::memcpy(matchCounts.data(), mapped.pData, sizeof(matchCounts));
		context->Unmap(countReadbacks[slot].get(), 0);
	}
	CopyBuffer(countReadbacks[slot].get(), debugCounts->UAV());
}

void RTGI::LogStatistics()
{
	constexpr uint kInterval = 120;
	if (++logFrame % kInterval != 0)
		return;
	const auto& s = tracker->GetStatistics();
	logger::info("[RTGI] objects {} placed {} glowing {} moving {} | meshes {} triangles {} | pending {} meshes {} bakes | walk {} frames | top level builds {} | read back {} unreadable {} corrected {} | {} MB | cpu {:.3f} ms peak {:.3f} | background: top level {:.2f} ms, meshes {:.0f} ms in all",
		s.instances, s.placed, s.glowing, s.moving, s.meshes, s.triangles, s.pendingMeshes, s.pendingBakes, s.walkFrames, s.topLevelBuilds, s.readBack, s.unreadable, s.corrected, s.bytes >> 20, s.cpuMs, s.cpuPeakMs, s.topLevelMs, s.meshMs);
	logger::info("[RTGI] probes: pending {} full {} slices {} of {} rays | at rest {} seen {} lighting them {} | events {} | settled {}", pending.size(), fullCount, sliceCount, kSliceRays, inactiveCount, seenCount, litCount, eventCount, sceneSettled);
	if (settings.DebugView == kDebugMatch)
		logger::info("[RTGI] pixels: match {} screen only {} traced only {} sky {}", matchCounts[0], matchCounts[1], matchCounts[2], matchCounts[3]);
}
