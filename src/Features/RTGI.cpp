#include "RTGI.h"

#include <DirectXTex.h>

#include <DDSTextureLoader.h>

#include "CloudShadows.h"
#include "Deferred.h"
#include "Effects11.h"
#include "ExponentialHeightFog.h"
#include "Globals.h"
#include "HairSpecular.h"
#include "I18n/I18n.h"
#include "IBL.h"
#include "LightLimitFix.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "ShaderCache.h"
#include "State.h"
#include "TerrainShadows.h"
#include "TruePBR.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/UI.h"
#include "ViewAtmosphere.h"

#define I18N_KEY_PREFIX "feature.rtgi."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RTGI::Settings,
	DiffuseLight,
	Reflections,
	UpdateTime,
	Hysteresis,
	SkyIntensity,
	DiffuseBoost,
	GameAmbient,
	AmbientInterior,
	AmbientExterior,
	InteriorSun,
	MultiBounce,
	ReflectDynamic,
	AmbientOcclusion,
	OcclusionQuality,
	NormalBias,
	ViewBias,
	SurfaceDistance,
	DebugView,
	LogStatistics)

namespace
{
	constexpr float kUnitsPerMetre = 1.0f / Util::Units::GAME_UNIT_TO_M;

	// State::isMapMenuOpen is only updated once the first frame of the map is drawn
	bool MapIsOpen()
	{
		return globals::game::ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
	}

	// The shaders repeat these. Mirrors Common.hlsli and DebugCS.hlsl
	constexpr uint kIrradianceTile = 8;
	constexpr uint kDistanceTile = 16;
	constexpr uint kRadianceTile = 32;
	constexpr uint kRadianceMap = (kRadianceTile - 2) * (kRadianceTile - 2);  // Texels without the border
	constexpr uint kRotations = 64;                                           // Mirrors ROTATIONS in Common.hlsli
	constexpr uint kBlock = 8;
	constexpr uint kEventRetrace = 1;
	constexpr uint kEventInactive = 2;
	constexpr uint kEventActive = 3;
	constexpr uint kDebugMatch = 6;  // Last view of the traced scene
	constexpr uint kDebugReflection = 12;
	constexpr uint kDebugDynamic = 13;
	constexpr uint kDebugViews = 14;
	constexpr std::array<const char*, 3> kOcclusionSamples{ "8", "12", "16" };  // Per OcclusionQuality
	constexpr uint kSceneViews = 31;
	constexpr uint kFilteredSkyView = 19;
	constexpr uint kListView = 11;
	constexpr uint kColorView = 15;
	constexpr uint kReflectorView = 16;
	constexpr uint kForwardDynamicView = 33;
	constexpr uint kDebugDynamicView = 33;  // Top level of the dynamic BVH, only for the debug views
	constexpr uint kInteriorSuns = 3;
	constexpr uint kGameAmbients = 2;
	constexpr float kMostBoost = 4.0f;
	constexpr uint kDepthView = 12;
	constexpr uint kForwardOcclusionView = 58;
	constexpr uint kForwardTableView = 32;
	constexpr uint kKeptShadowView = 102;  // Mirrors LightLimitFix.hlsli
	constexpr uint kForwardGridView = 59;
	constexpr uint kForwardView = 50;  // First of kForwardViews
	constexpr uint kForwardViews = 4;
	constexpr uint kForwardRadianceView = 30;  // The far field follows
	constexpr uint kForwardSkyView = 56;       // The broad atlas follows
	constexpr uint kIrradianceView = 14;
	constexpr uint kTerrainView = 60;    // Mirrors TerrainShadows.hlsli
	constexpr uint kProbeCellView = 29;  // Mirrors ProbeCell in Common.hlsli
	constexpr uint kMaxOutputs = 8;
	constexpr uint kCubeFaces = 6;
	constexpr uint kArguments = 4;     // Three group counts, then the number of entries
	constexpr uint kRequestLists = 2;  // Screen, then rays. The buffer starts with their counters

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

	// Indirect dispatch arguments with an entry counter
	std::unique_ptr<Buffer> MakeArguments(const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = kArguments * sizeof(uint);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
		auto buffer = std::make_unique<Buffer>(desc, nullptr, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R32_UINT;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = kArguments;
		buffer->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R32_UINT;
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = kArguments;
		buffer->CreateUAV(uav);
		return buffer;
	}

	void ClearArguments(const Buffer& a_arguments)
	{
		constexpr std::array<uint, kArguments> kNone{ 0, 1, 1, 0 };
		globals::d3d::context->UpdateSubresource(a_arguments.resource.get(), 0, nullptr, kNone.data(), 0, 0);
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

	// 16 bit entries, which structured buffers do not support
	std::unique_ptr<Buffer> MakeTable(uint a_count, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_count * sizeof(std::uint16_t);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		auto buffer = std::make_unique<Buffer>(desc, nullptr, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R16_UINT;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = a_count;
		buffer->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R16_UINT;
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = a_count;
		buffer->CreateUAV(uav);
		return buffer;
	}

	winrt::com_ptr<ID3D11Resource> ResourceOf(ID3D11View* a_view)
	{
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		return resource;
	}

	void CopyBuffer(ID3D11Buffer* a_to, ID3D11UnorderedAccessView* a_from)
	{
		globals::d3d::context->CopyResource(a_to, ResourceOf(a_from).get());
	}

	// Binds from slot 0. Unbinds all outputs first, as they are often the next inputs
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

	// Registers of PhysicalSky's shaders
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
	const char* const problems[]{
		nullptr,
		T(TKEY("problem_lights"), "Not running: needs Light Limit Fix."),
		T(TKEY("problem_card"), "Not running: this graphics card lacks a feature it needs."),
		T(TKEY("problem_memory"), "Not running: out of graphics memory. See the log."),
		T(TKEY("problem_compiling"), "Starts when its shaders are compiled."),
		T(TKEY("problem_shaders"), "Not running: a shader failed to compile. See the log."),
	};
	if (const auto* text = problems[static_cast<std::size_t>(problem)])
		ImGui::TextColored(problem == Problem::kCompiling ? Util::Colors::GetWarning() : Util::Colors::GetError(), "%s", text);
	const auto tooltip = [](const char* a_text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_text);
	};
	ImGui::Checkbox(T(TKEY("diffuse_light"), "Diffuse Light"), &settings.DiffuseLight);
	tooltip(T(TKEY("diffuse_light_tooltip"), "Lights surfaces by the light that bounces around them. Without it the game's ambient light and ambient occlusion are used."));
	ImGui::Checkbox(T(TKEY("reflections"), "Reflections"), &settings.Reflections);
	tooltip(T(TKEY("reflections_tooltip"), "Water and shiny surfaces reflect what surrounds them. With Diffuse Light off too, nothing is traced, which is the fastest."));

	ImGui::SeparatorText(T(TKEY("light"), "Light"));
	ImGui::BeginDisabled(!settings.Reflections);
	ImGui::SliderFloat(T(TKEY("sky_intensity"), "Reflected Sky"), &settings.SkyIntensity, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("sky_intensity_tooltip"), "Brightness of the sky in the reflections of shiny surfaces. Water is not affected."));
	ImGui::EndDisabled();
	ImGui::BeginDisabled(!SwitchedOn());
	ImGui::SliderFloat(T(TKEY("diffuse_boost"), "Diffuse Colour Boost"), &settings.DiffuseBoost, 1.0f, kMostBoost, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("diffuse_boost_tooltip"), "Brightens the colours that light bounces off, so that more of it reaches dark places. Surfaces themselves look the same. 1 is physically correct."));
	const char* const ambients[] = {
		T(TKEY("game_ambient_everywhere"), "On All Surfaces"),
		T(TKEY("game_ambient_bounced"), "Only Bounced"),
	};
	static_assert(IM_ARRAYSIZE(ambients) == kGameAmbients);
	ImGui::Combo(T(TKEY("game_ambient"), "Game's Ambient Light"), (int*)&settings.GameAmbient, ambients, IM_ARRAYSIZE(ambients));
	tooltip(T(TKEY("game_ambient_tooltip"), "The game lights every surface evenly from all sides. This light can be added to all surfaces, or only to what the probes see, so that it arrives as soft bounced light."));
	ImGui::SliderFloat(T(TKEY("ambient_interior"), "Ambient Intensity: Interiors"), &settings.AmbientInterior, 0.0f, 1.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("ambient_interior_tooltip"), "How much of the game's ambient light is added. 0 uses only the traced light."));
	ImGui::SliderFloat(T(TKEY("ambient_exterior"), "Ambient Intensity: Exteriors"), &settings.AmbientExterior, 0.0f, 1.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("ambient_exterior_tooltip"), "How much of the game's ambient light is added outdoors. Rays that reach the sky already bring this light, so this comes on top of it."));
	const char* const suns[] = {
		T(TKEY("interior_sun_game"), "As in the Game"),
		T(TKEY("interior_sun_bounced"), "Only Bounced"),
		T(TKEY("interior_sun_shadowed"), "Only Bounced, With Shadows"),
	};
	static_assert(IM_ARRAYSIZE(suns) == kInteriorSuns);
	ImGui::Combo(T(TKEY("interior_sun"), "Directional Light: Interiors"), (int*)&settings.InteriorSun, suns, IM_ARRAYSIZE(suns));
	tooltip(T(TKEY("interior_sun_tooltip"), "Many interiors have a directional light without shadows, which lights every surface from one side. It can be left out there and only light what the probes see, so that it arrives as soft bounced light."));
	ImGui::Checkbox(T(TKEY("multi_bounce"), "Multiple Bounces"), &settings.MultiBounce);
	tooltip(T(TKEY("multi_bounce_tooltip"), "Light keeps bouncing between surfaces instead of only once. Costs little."));
	ImGui::EndDisabled();
	ImGui::BeginDisabled(!settings.Reflections);
	ImGui::Checkbox(T(TKEY("reflect_dynamic"), "Characters and Loose Objects in Reflections"), &settings.ReflectDynamic);
	tooltip(T(TKEY("reflect_dynamic_tooltip"), "Water and shiny surfaces reflect nearby people, creatures and loose objects. Costs one ray per reflective pixel while any are near."));
	ImGui::EndDisabled();
	ImGui::BeginDisabled(!settings.DiffuseLight);
	ImGui::Checkbox(T(TKEY("ambient_occlusion"), "Ambient Occlusion"), &settings.AmbientOcclusion);
	tooltip(T(TKEY("ambient_occlusion_tooltip"), "Contact shadows in corners and creases, for ambient light and for all lights."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("quality"), "Quality"));
	{
		auto _ = Util::DisableGuard(!settings.AmbientOcclusion || !settings.DiffuseLight);
		const char* const qualities[] = {
			T(TKEY("occlusion_quality_low"), "Low"),
			T(TKEY("occlusion_quality_normal"), "Normal"),
			T(TKEY("occlusion_quality_high"), "High"),
		};
		static_assert(IM_ARRAYSIZE(qualities) == kOcclusionSamples.size());
		ImGui::Combo(T(TKEY("occlusion_quality"), "Ambient Occlusion Quality"), (int*)&settings.OcclusionQuality, qualities, IM_ARRAYSIZE(qualities));
	}
	tooltip(T(TKEY("occlusion_quality_tooltip"), "Samples per pixel: 8, 12 or 16. More samples are less noisy but cost more."));
	ImGui::SliderFloat(T(TKEY("update_time"), "Update Time"), &settings.UpdateTime, 0.25f, 4.0f, "%.2f s", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("update_time_tooltip"), "Time in which nearby visible probes update completely, at least 32 frames. Distant and hidden probes take longer. Higher values cost less but react more slowly."));
	ImGui::SliderFloat(T(TKEY("hysteresis"), "Hysteresis"), &settings.Hysteresis, 0.0f, 0.99f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("hysteresis_tooltip"), "Share of its previous light a probe keeps in each update. Higher values are more stable but react more slowly."));
	ImGui::SliderFloat(T(TKEY("normal_bias"), "Normal Bias"), &settings.NormalBias, 0.0f, 1.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("normal_bias_tooltip"), "Offsets probe lookups away from the surface. Raise it if surfaces show dark patches."));
	ImGui::SliderFloat(T(TKEY("view_bias"), "View Bias"), &settings.ViewBias, 0.0f, 2.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("view_bias_tooltip"), "Offsets probe lookups towards the camera."));
	ImGui::SliderFloat(T(TKEY("surface_distance"), "Probe Surface Distance"), &settings.SurfaceDistance, 0.0f, 0.5f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("surface_distance_tooltip"), "Probes closer to a surface than this move away from it."));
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
		T(TKEY("debug_view_dynamic"), "Traced Dynamic Objects"),
	};
	int view = static_cast<int>(std::min(settings.DebugView, kDebugViews - 1));
	if (ImGui::Combo(T(TKEY("debug_view"), "Debug View"), &view, views.data(), static_cast<int>(views.size())))
		settings.DebugView = static_cast<uint>(view);
	if (settings.DebugView) {
		const std::lock_guard lock(shaderMutex);
		const auto state = shaders[kDebug].state;
		if (state == ShaderState::kFailed)
			ImGui::TextColored(Util::Colors::GetError(), "%s", T(TKEY("debug_view_failed"), "The shader of the debug views failed to compile. See the log."));
		else if (state != ShaderState::kReady)
			ImGui::TextColored(Util::Colors::GetWarning(), "%s", T(TKEY("debug_view_compiling"), "Appears when its shader is compiled."));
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
	line(T(TKEY("stat_memory"), "Memory"), std::format("{} MB", (s.bytes + fixedBytes) >> 20));
	line(T(TKEY("stat_cpu"), "Scene tracking (peak)"), std::format("{:.2f} ms ({:.2f} ms)", s.cpuMs, s.cpuPeakMs));
	line(T(TKEY("stat_dynamic"), "Characters and loose objects (posed, CPU time per frame)"), std::format("{} ({}, {:.2f} ms)", s.dynamicMeshes, s.posedMeshes, s.dynamicMs));
	line(T(TKEY("stat_probes_used"), "Probes in use"), std::format("{} / {}", heldCount, kProbes));
	line(T(TKEY("stat_probes"), "Grid points skipped (inside or far from geometry)"), std::format("{}", RestingCount()));
}

#undef I18N_KEY_PREFIX

void RTGI::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.UpdateTime = std::clamp(settings.UpdateTime, 0.25f, 4.0f);
	settings.Hysteresis = std::clamp(settings.Hysteresis, 0.0f, 0.99f);
	settings.SkyIntensity = std::clamp(settings.SkyIntensity, 0.0f, 4.0f);
	settings.NormalBias = std::clamp(settings.NormalBias, 0.0f, 1.0f);
	settings.ViewBias = std::clamp(settings.ViewBias, 0.0f, 2.0f);
	settings.SurfaceDistance = std::clamp(settings.SurfaceDistance, 0.0f, 0.5f);
	settings.DiffuseBoost = std::clamp(settings.DiffuseBoost, 1.0f, kMostBoost);
	settings.GameAmbient = std::min(settings.GameAmbient, kGameAmbients - 1);
	settings.AmbientInterior = std::clamp(settings.AmbientInterior, 0.0f, 1.0f);
	settings.AmbientExterior = std::clamp(settings.AmbientExterior, 0.0f, 1.0f);
	settings.InteriorSun = std::min(settings.InteriorSun, kInteriorSuns - 1);
	settings.OcclusionQuality = std::min(settings.OcclusionQuality, static_cast<uint>(kOcclusionSamples.size() - 1));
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
	// Before the resources are created, which would only take memory
	if (!globals::features::lightLimitFix.loaded) {
		loaded = false;
		failedLoadedMessage = T("feature.rtgi.problem_lights", "Not running: needs Light Limit Fix.");
		logger::warn("[RTGI] {}", failedLoadedMessage);
		return;
	}
	RTGIScene::SceneTracker::InstallHooks();
}

void RTGI::GameReset()
{
	resetRequested = true;
}

// The probes and RTGI's own ambient occlusion already darken occluded places. The game's ambient occlusion would darken
// them again
void RTGI::UseGameOcclusion(bool a_use)
{
	// Frames are presented before the game has created it
	const auto* manager = globals::game::imageSpaceManager;
	if (!manager)
		return;
	const auto& occlusion = manager->GetRuntimeData().BSImagespaceShaderISSAOBlurH;
	if (!occlusion)
		return;
	if (!a_use) {
		if (!gameOcclusion)
			gameOcclusion = occlusion->enableSAO;
		occlusion->enableSAO = false;
	} else if (gameOcclusion) {
		occlusion->enableSAO = *gameOcclusion;
		gameOcclusion.reset();
	}
}

RTGI::Problem RTGI::FindProblem()
{
	if (!globals::features::lightLimitFix.loaded)
		return Problem::kLights;
	if (!formatsSupported)
		return Problem::kCard;
	if (outOfMemory)
		return Problem::kMemory;
	// Without the others only their own effect is missing
	constexpr std::array kNeeded{ kBake, kBakeLandscape, kUpdateTable, kReset, kListRays, kTrace, kBlendIrradiance, kBlendDistance, kBlendRadiance, kPlace, kFilterSky, kFarField, kSelectBlocks, kGatherBlocks, kUpscale, kGatherMissed };
	Problem found = Problem::kNone;
	for (const auto kernel : kNeeded) {
		if (GetShader(kernel))
			continue;
		const std::lock_guard lock(shaderMutex);
		if (shaders[kernel].state == ShaderState::kFailed)
			return Problem::kShaders;
		found = Problem::kCompiling;
	}
	return found;
}

void RTGI::Reset()
{
	// DrawIrradiance does not run while the shaders are switched off
	const bool enabled = globals::shaderCache->IsEnabled();
	if (!enabled)
		UseGameOcclusion(true);
	if (clearRequested.exchange(false))
		ReleaseShaders();
	if (tracker) {
		if (!enabled)
			tracker->Stop();
		tracker->EndFrame(globals::state->isLoadingMenuOpen);
	}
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
	// The probe shaders read these formats from textures they write, which Direct3D 11 leaves optional
	formatsSupported = std::ranges::all_of(std::array{ DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT }, [&](DXGI_FORMAT a_format) {
		D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{ .InFormat = a_format };
		return SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) && (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD);
	});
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
	Util::SetResourceName(clampSampler.get(), "RTGI::ClampSampler");
	Util::SetResourceName(wrapSampler.get(), "RTGI::WrapSampler");
	Util::SetResourceName(borderSampler.get(), "RTGI::BorderSampler");

	constantBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Constants>(), "RTGI::CB");
	traceListBuffer = MakeBuffer<TraceEntry>(kProbes, "RTGI::TraceList", true);
	resetListBuffer = MakeBuffer<DirectX::XMUINT2>(kProbes, "RTGI::ResetList", true);
	forwardGrid = MakeBuffer<ForwardGrid>(1, "RTGI::ForwardGrid", true);
	lightCells = MakeBuffer<uint>(RTGIScene::LightGrid::kMostWords, "RTGI::LightCells", true);
	PlaceLights({});
	rays = MakeBuffer<DirectX::XMUINT2>(kProbes * kRaysPerProbe, "RTGI::Rays");
	previousRays = MakeBuffer<DirectX::XMUINT2>(kProbes * kSliceRays, "RTGI::PreviousRays");
	rayTable = MakeBuffer<DirectX::XMUINT3>(kRotations * kRadianceMap, "RTGI::RayTable");
	probeInfo = MakeBuffer<uint>(kProbes, "RTGI::ProbeInfo");
	probeData = MakeBuffer<float4>(kProbes, "RTGI::ProbeData");
	probeVariability = MakeBuffer<float>(kProbes, "RTGI::ProbeVariability");
	events = MakeBuffer<uint>(kMaxEvents + 1, "RTGI::Events");
	probeUse = MakeBuffer<uint>(kProbes, "RTGI::ProbeUse");
	probeCell = MakeBuffer<uint>(kProbes, "RTGI::ProbeCell");
	requests = MakeBuffer<uint>((kRequestLists * (1 + kMaxRequests)) + kRequestFilter, "RTGI::Requests");
	tableChanges = MakeBuffer<DirectX::XMUINT2>(kMostChanges, "RTGI::TableChanges", true);
	probeTable = MakeTable(kPlaces, "RTGI::ProbeTable");
	debugCounts = MakeBuffer<uint>(static_cast<uint>(matchCounts.size()), "RTGI::DebugCounts");
	for (uint i = 0; i < kReadbacks; ++i) {
		useReadbacks[i] = MakeReadback(kProbes * sizeof(uint), "RTGI::UseReadback");
		requestReadbacks[i] = MakeReadback((kRequestLists * (1 + kMaxRequests)) * sizeof(uint), "RTGI::RequestReadback");
		eventReadbacks[i] = MakeReadback((kMaxEvents + 1) * sizeof(uint), "RTGI::EventReadback");
		countReadbacks[i] = MakeReadback(static_cast<uint>(sizeof(matchCounts)), "RTGI::CountReadback");
	}

	constexpr uint tilesX = kTilesAcross, tilesY = kProbes / kTilesAcross;
	irradianceAtlas = MakeTexture(tilesX * kIrradianceTile, tilesY * kIrradianceTile, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::IrradianceAtlas");
	irradianceSum = MakeTexture(tilesX * kIrradianceTile, tilesY * kIrradianceTile, DXGI_FORMAT_R32G32B32A32_FLOAT, "RTGI::IrradianceSum");
	broadAtlas = MakeTexture(tilesX * kIrradianceTile, tilesY * kIrradianceTile, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::BroadAtlas");
	broadSum = MakeTexture(tilesX * kIrradianceTile, tilesY * kIrradianceTile, DXGI_FORMAT_R32G32B32A32_FLOAT, "RTGI::BroadSum");
	distanceAtlas = MakeTexture(tilesX * kDistanceTile, tilesY * kDistanceTile, DXGI_FORMAT_R16G16_FLOAT, "RTGI::DistanceAtlas");
	distanceSum = MakeTexture(tilesX * kDistanceTile, tilesY * kDistanceTile, DXGI_FORMAT_R32G32B32A32_FLOAT, "RTGI::DistanceSum");
	radianceAtlas = MakeTexture(tilesX * kRadianceTile, tilesY * kRadianceTile, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::RadianceAtlas");

	const uint width = globals::game::graphicsState->screenWidth, height = globals::game::graphicsState->screenHeight;
	irradianceTexture = MakeTexture(width, height, DXGI_FORMAT_R11G11B10_FLOAT, "RTGI::Irradiance");
	reflectedDynamic = MakeTexture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::ReflectedDynamic");
	rawOcclusionTexture = MakeTexture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, "RTGI::RawOcclusion");
	occlusionTexture = MakeTexture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, "RTGI::Occlusion");
	CreatePackedDepth(width, height);
	if (const auto result = DirectX::CreateDDSTextureFromFile(device, L"Data\\Shaders\\RTGI\\CORTAO\\OccluderLookup.dds", nullptr, occluderTable.put()); SUCCEEDED(result)) {
		Util::SetResourceName(occluderTable.get(), "RTGI::OccluderLookup SRV");
		Util::SetResourceName(ResourceOf(occluderTable.get()).get(), "RTGI::OccluderLookup");
	} else {
		logger::error("[RTGI] No ambient occlusion: cannot load Shaders/RTGI/CORTAO/OccluderLookup.dds ({:08X})", static_cast<std::uint32_t>(result));
	}
	const uint blocks = DivideRoundUp(width, kBlock) * DivideRoundUp(height, kBlock);
	blockPixels = MakeBuffer<uint>(blocks * 2, "RTGI::BlockPixels");
	struct BlockSample  // Mirrors Screen.hlsli
	{
		float3 root;
		uint normal;
		float3 position;
		float3 slope[3];
	};
	blockSamples = MakeBuffer<BlockSample>(blocks * 2, "RTGI::BlockSamples");
	missedPixels = MakeBuffer<uint>(width * height, "RTGI::MissedPixels");

	missedArguments = MakeArguments("RTGI::MissedArguments");
	struct DynamicHit  // Mirrors Dynamic.hlsli
	{
		float3 position;
		uint pixel;
		uint normal;
		uint albedo;
		uint glow[2];
	};
	// Few pixels reflect a dynamic object. Hits beyond this number are left out
	constexpr uint kShadeGroup = 64;  // Mirrors ShadeDynamicCS.hlsl
	dynamicHits = MakeBuffer<DynamicHit>(std::min(DivideRoundUp(width * height / 4, kShadeGroup), static_cast<uint>(D3D11_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)) * kShadeGroup, "RTGI::DynamicHits");
	dynamicArguments = MakeArguments("RTGI::DynamicArguments");

	// Copy of the game's sky cube map with a full mip chain, for prefiltering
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
	farFieldTexture = MakeCube(kFarFieldSide, kCubeMips, "RTGI::FarField");
	for (uint mip = 0; mip < kCubeMips; ++mip) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uav.Texture2DArray.MipSlice = mip;
		uav.Texture2DArray.ArraySize = kCubeFaces;
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(filteredSky->resource.get(), &uav, filteredSkyMips[mip].put()));
		Util::SetResourceName(filteredSkyMips[mip].get(), "RTGI::FilteredSky Mip%u UAV", mip);
	}

	for (const auto* texture : { &irradianceAtlas, &irradianceSum, &broadAtlas, &broadSum, &distanceAtlas, &distanceSum, &radianceAtlas, &irradianceTexture, &reflectedDynamic, &rawOcclusionTexture, &occlusionTexture }) {
		const auto& desc = (*texture)->desc;
		fixedBytes += static_cast<std::uint64_t>(desc.Width) * desc.Height * DirectX::BitsPerPixel(desc.Format) / CHAR_BIT;
		// Read and written every frame. Where video memory runs out, the game's textures give way first
		(*texture)->resource->SetEvictionPriority(DXGI_RESOURCE_PRIORITY_HIGH);
	}
	for (const auto* buffer : { &rays, &previousRays, &requests, &tableChanges, &blockPixels, &blockSamples, &missedPixels, &dynamicHits }) {
		D3D11_BUFFER_DESC desc{};
		winrt::com_ptr<ID3D11Buffer> resource;
		ResourceOf((*buffer)->SRV()).as(resource);
		resource->GetDesc(&desc);
		fixedBytes += desc.ByteWidth;
	}
	fixedBytes += kPlaces * sizeof(std::uint16_t);
	for (uint mip = 0; mip < packedDepth->desc.MipLevels; ++mip)
		fixedBytes += static_cast<std::uint64_t>(std::max(width >> mip, 1u)) * std::max(height >> mip, 1u) * sizeof(float);

	probes.resize(kProbes);
	table.resize(kPlaces);
	isRequested.resize(kPlaces);
	ReleaseAll();
	tracker = std::make_unique<RTGIScene::SceneTracker>();
}

void RTGI::DataLoaded()
{
	// Not in SetupResources: the shaders depend on the colour pipeline, which is only chosen after all features are set up
	// The debug views request their own once one is chosen
	for (uint kernel = 0; kernel < kDebug; ++kernel)
		GetShader(static_cast<Kernel>(kernel));
}

void RTGI::ClearShaderCache()
{
	// The file watcher calls this from its own thread
	clearRequested = true;
}

void RTGI::ReleaseShaders()
{
	{
		const std::lock_guard lock(shaderMutex);
		for (auto& shader : shaders) {
			shader.program = shader.finished = nullptr;
			shader.state = ShaderState::kNone;
			++shader.request;
		}
	}
	// The colour pipeline may have changed, which affects the baked colours and the light in the probes
	if (tracker)
		tracker->ForgetColors();
	restartProbes = true;
	raysListed = false;
}

ID3D11ComputeShader* RTGI::GetShader(Kernel a_kernel)
{
	static constexpr std::array<const wchar_t*, kKernelCount> kPaths{
		L"Data\\Shaders\\RTGI\\BakeCS.hlsl",
		L"Data\\Shaders\\RTGI\\BakeCS.hlsl",
		L"Data\\Shaders\\RTGI\\PoseCS.hlsl",
		L"Data\\Shaders\\RTGI\\PoseCS.hlsl",
		L"Data\\Shaders\\RTGI\\UpdateTableCS.hlsl",
		L"Data\\Shaders\\RTGI\\ResetProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\ListRaysCS.hlsl",
		L"Data\\Shaders\\RTGI\\TraceProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlendIrradianceCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlendDistanceCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlendRadianceCS.hlsl",
		L"Data\\Shaders\\RTGI\\PlaceProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\FilterSkyCS.hlsl",
		L"Data\\Shaders\\RTGI\\FarFieldCS.hlsl",
		L"Data\\Shaders\\RTGI\\SelectBlocksCS.hlsl",
		L"Data\\Shaders\\RTGI\\GatherBlocksCS.hlsl",
		L"Data\\Shaders\\RTGI\\UpscaleCS.hlsl",
		L"Data\\Shaders\\RTGI\\GatherMissedCS.hlsl",
		L"Data\\Shaders\\RTGI\\TraceDynamicCS.hlsl",
		L"Data\\Shaders\\RTGI\\ShadeDynamicCS.hlsl",
		L"Data\\Shaders\\RTGI\\TraceDynamicCS.hlsl",
		L"Data\\Shaders\\RTGI\\ShadeDynamicCS.hlsl",
		L"Data\\Shaders\\RTGI\\OcclusionPrepassCS.hlsl",
		L"Data\\Shaders\\RTGI\\OcclusionCS.hlsl",
		L"Data\\Shaders\\RTGI\\OcclusionFilterCS.hlsl",
		L"Data\\Shaders\\RTGI\\DebugCS.hlsl",
	};
	auto& shader = shaders[a_kernel];
	const std::lock_guard lock(shaderMutex);
	if (shader.finished)
		shader.program = std::exchange(shader.finished, nullptr);
	const uint quality = std::min(settings.OcclusionQuality, static_cast<uint>(kOcclusionSamples.size() - 1));
	// The shader of the old quality stays in use until the new one is compiled
	const bool stale = a_kernel == kOcclusion && std::exchange(occlusionQuality, quality) != quality;
	if (shader.state == ShaderState::kNone || stale) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (a_kernel == kBakeLandscape)
			defines.push_back({ "LANDSCAPE", "" });
		if (a_kernel == kRefitNodes)
			defines.push_back({ "REFIT", "" });
		if (a_kernel == kOcclusion)
			defines.push_back({ "CORTAO_SAMPLE_COUNT", kOcclusionSamples[quality] });
		if (a_kernel == kTraceWaterDynamic || a_kernel == kShadeWaterDynamic)
			defines.push_back({ "WATER", "" });
		if (a_kernel == kBake && globals::features::hairSpecular.loaded)
			defines.push_back({ "CS_HAIR", "" });
		if (globals::features::ibl.loaded)
			defines.push_back({ "IBL", "" });
		if (globals::features::terrainShadows.loaded)
			defines.push_back({ "TERRAIN_SHADOWS", "" });
		if (globals::features::cloudShadows.loaded)
			defines.push_back({ "CLOUD_SHADOWS", "" });
		if (globals::features::physicalSky.loaded)
			defines.push_back({ "PHYSICAL_SKY", "" });
		if (globals::features::exponentialHeightFog.loaded)
			defines.push_back({ "EXP_HEIGHT_FOG", "" });
		// Its colour settings change with the time of day, so hits apply them and the bake does not
		if (globals::features::effects11.IsActive() && a_kernel != kBake && a_kernel != kBakeLandscape)
			defines.push_back({ "EFFECTS11", "" });
		shader.state = ShaderState::kCompiling;
		globals::shaderCache->EnqueueComputeShaderCompile(kPaths[a_kernel], "main", std::move(defines), [this, &shader, request = ++shader.request](ID3D11ComputeShader* a_program) {
			winrt::com_ptr<ID3D11ComputeShader> program;
			program.attach(a_program);
			const std::lock_guard guard(shaderMutex);
			if (shader.request != request)
				return;
			shader.state = program ? ShaderState::kReady : ShaderState::kFailed;
			shader.finished = std::move(program);
		});
	}
	return shader.program.get();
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
	// Events are read back kReadbacks frames late to avoid a stall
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
		// Ignores events from before the probe's current assignment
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
	for (uint i = 0; i < kProbes; ++i) {
		auto& probe = probes[i];
		const std::uint64_t frame = use[i] >> 1;
		// From before the probe's current assignment
		if (frame < probe.resetAt)
			continue;
		if (use[i] & 1) {
			probe.lightsAt = frame;
		} else if (frame != probe.seenAt) {
			probe.seenAt = frame;
			probe.leftAt = clock;
		}
	}
	context->Unmap(useReadbacks[slot].get(), 0);
}

namespace
{
	constexpr float kSpacing = 2.0f * kUnitsPerMetre;  // Between probes
	constexpr float kFineSpacing = 0.5f * kSpacing;    // Fine grid
	constexpr float kCellSize = 4096.0f;

	uint RingPlace(const DirectX::XMINT3& a_coord, const DirectX::XMINT3& a_ring)
	{
		return static_cast<uint>((a_coord.x & (a_ring.x - 1)) + a_ring.x * ((a_coord.y & (a_ring.y - 1)) + a_ring.y * (a_coord.z & (a_ring.z - 1))));
	}
}

uint RTGI::PlaceOf(const GridPoint& a_point)
{
	return a_point.fine ? kRingPlaces + RingPlace(a_point.coord, { kFineSide, kFineSide, kFineSide }) : RingPlace(a_point.coord, kRing);
}

bool RTGI::InWindow(const GridPoint& a_point) const
{
	const auto inside = [](int a_at, int a_base, int a_count) { return a_at >= a_base && a_at < a_base + a_count; };
	const auto& at = a_point.coord;
	const auto& base = a_point.fine ? fineBase : gridBase;
	const auto counts = a_point.fine ? DirectX::XMINT3{ kFineSide, kFineSide, kFineSide } : gridCounts;
	return inside(at.x, base.x, counts.x) && inside(at.y, base.y, counts.y) && inside(at.z, base.z, counts.z);
}

bool RTGI::NearEye(const GridPoint& a_point) const
{
	const auto inside = [](int a_at, int a_base, int a_half) { return a_at >= a_base && a_at < a_base + 2 * a_half; };
	const auto& at = a_point.coord;
	return !a_point.fine && inside(at.x, nearCorner.x, kNearHalf.x) && inside(at.y, nearCorner.y, kNearHalf.y) && inside(at.z, nearCorner.z, kNearHalf.z);
}

float RTGI::EyeDistance(const ProbeState& a_probe) const
{
	const float spacing = a_probe.point.fine ? kFineSpacing : kSpacing;
	const auto& at = a_probe.point.coord;
	return float3::Distance({ at.x * spacing, at.y * spacing, at.z * spacing }, gridEye);
}

float RTGI::DistanceRate(const ProbeState& a_probe) const
{
	return std::min(1.0f, kFullRateDistance * kUnitsPerMetre / std::max(EyeDistance(a_probe), 1.0f));
}

void RTGI::Release(uint a_probe)
{
	auto& probe = probes[a_probe];
	const uint place = PlaceOf(probe.point);
	table[place] = 0;
	changedPlaces.push_back(place);
	probe = {};
	// Readbacks still in flight belong to the old assignment
	probe.resetAt = scheduleFrame;
	freeProbes.push_back(a_probe);
}

void RTGI::ReleaseAll()
{
	resting = {};
	std::ranges::fill(table, std::uint16_t{ 0 });
	tableStale = true;
	changedPlaces.clear();
	pending.clear();
	freeProbes.resize(kProbes);
	for (uint i = 0; i < kProbes; ++i) {
		freeProbes[i] = kProbes - 1 - i;
		probes[i] = {};
		probes[i].resetAt = scheduleFrame;
	}
}

std::size_t RTGI::RestingCount() const
{
	std::size_t count = 0;
	for (const auto& points : resting)
		count += points.size();
	return count;
}

void RTGI::Hold(const GridPoint& a_point, uint a_trial)
{
	const uint place = PlaceOf(a_point);
	if (freeProbes.empty() || table[place] != (a_trial ? kResting : 0))
		return;
	const uint index = freeProbes.back();
	freeProbes.pop_back();
	if (!a_trial) {
		table[place] = static_cast<std::uint16_t>(index + 1);
		changedPlaces.push_back(place);
	}
	resetList.push_back({ index, place });
	auto& probe = probes[index];
	probe = {};
	probe.held = true;
	probe.point = a_point;
	probe.trial = static_cast<std::uint8_t>(a_trial);
	probe.resetAt = scheduleFrame;
	// Staggered, so that every frame has about the same number of updates
	probe.due = std::fmod(static_cast<float>(index) * std::numbers::phi_v<float>, 1.0f);
	Queue(index);
}

void RTGI::Ask(const GridPoint& a_point)
{
	// MakeRoom frees one probe per request, so repeats would cost probes that are still needed
	const uint place = PlaceOf(a_point);
	if (table[place] || isRequested[place])
		return;
	isRequested[place] = true;
	requested.push_back(a_point);
}

void RTGI::LeaveBehind(bool a_fine)
{
	for (uint i = 0; i < kProbes; ++i)
		if (probes[i].held && probes[i].point.fine == a_fine && !InWindow(probes[i].point))
			Release(i);
	for (auto& points : resting)
		std::erase_if(points, [&](const auto& a_rested) {
			if (a_rested.first.fine != a_fine || InWindow(a_rested.first))
				return false;
			const uint place = PlaceOf(a_rested.first);
			table[place] = 0;
			changedPlaces.push_back(place);
			return true;
		});
}

void RTGI::MoveGrid()
{
	const auto eye = Util::GetEyePosition();
	gridEye = { eye.x, eye.y, eye.z };
	const DirectX::XMINT3 at{ FloorDivide(eye.x, kSpacing), FloorDivide(eye.y, kSpacing), FloorDivide(eye.z, kSpacing) };
	// Horizontally the grid covers whole cells, vertically it follows the camera in steps of kStep points
	constexpr int kStep = 16;
	const auto start = [](float a_eye) { return FloorDivide((FloorDivide(a_eye, kCellSize) - kLoadedCells / 2) * kCellSize, kSpacing); };
	constexpr int kAcross = static_cast<int>(kLoadedCells * kCellSize / kSpacing) + 3;
	static_assert(kAcross <= kRing.x);
	DirectX::XMINT3 base{ start(eye.x), start(eye.y), gridBase.z };
	if (!gridPlaced || std::abs(at.z - (base.z + kRing.z / 2)) > kStep)
		base.z = at.z - kRing.z / 2;
	if (!gridPlaced || base.x != gridBase.x || base.y != gridBase.y || base.z != gridBase.z) {
		gridBase = base;
		gridCounts = { kAcross, kAcross, kRing.z };
		gridMovedAt = scheduleFrame;
		if (!gridPlaced) {
			ReleaseAll();
			arrivedAt = scheduleFrame;
		} else {
			LeaveBehind(false);
		}
	}
	const auto fineStart = [](float a_eye) { return FloorDivide(a_eye, kFineSpacing) + 1 - kFineSide / 2; };
	const DirectX::XMINT3 finer{ fineStart(eye.x), fineStart(eye.y), fineStart(eye.z) };
	if (finer.x != fineBase.x || finer.y != fineBase.y || finer.z != fineBase.z) {
		// Requests in flight may now map to a point at the opposite edge. Such probes are unused and soon released
		fineBase = finer;
		LeaveBehind(true);
	}
	const DirectX::XMINT3 corner{ at.x + 1 - kNearHalf.x, at.y + 1 - kNearHalf.y, at.z + 1 - kNearHalf.z };
	if (std::exchange(nearStale, false) || !gridPlaced || corner.x != nearCorner.x || corner.y != nearCorner.y || corner.z != nearCorner.z) {
		nearCorner = corner;
		for (int z = 0; z < 2 * kNearHalf.z; ++z)
			for (int y = 0; y < 2 * kNearHalf.y; ++y)
				for (int x = 0; x < 2 * kNearHalf.x; ++x) {
					Ask({ { corner.x + x, corner.y + y, corner.z + z } });
				}
	}
	gridPlaced = true;
}

void RTGI::Rest()
{
	constexpr std::uint64_t kJudged = 3 * kReadbacks;  // Frames after a full trace until its events have been read back
	for (uint i = 0; i < kProbes; ++i) {
		auto& probe = probes[i];
		if (!probe.held)
			continue;
		const uint place = PlaceOf(probe.point);
		if (probe.inactive) {
			resting[std::min<uint>(probe.trial, kRests - 1)].push_back({ probe.point, clock });
			Release(i);
			table[place] = kResting;
		} else if (probe.trial && probe.lit && !probe.pending && probe.tracedAt + kJudged < scheduleFrame) {
			probe.trial = 0;
			table[place] = static_cast<std::uint16_t>(i + 1);
			changedPlaces.push_back(place);
		}
	}
	const auto due = [&](uint a_tried) { return !resting[a_tried].empty() && resting[a_tried].front().second + kRestTime * (1u << a_tried) < clock; };
	// With a full pool there would be no probes to test resting points with
	if (freeProbes.empty() && scheduleFrame % kRoomForRays == 0 && std::ranges::any_of(std::views::iota(0u, kRests), due))
		MakeRoom(kTrials, false);
	std::erase_if(pending, [&](uint a_probe) { return !probes[a_probe].pending; });
	uint trials = 0;
	for (uint tried = 0; tried < kRests; ++tried) {
		auto& points = resting[tried];
		for (; trials < kTrials && due(tried) && !freeProbes.empty(); ++trials) {
			const auto point = points.front().first;
			points.pop_front();
			Hold(point, tried + 1);
		}
	}
}

bool RTGI::LightsSeen(const ProbeState& a_probe) const
{
	// Rays only mark the probes they use when they are traced, once per update cycle, which is longer in the distance. A
	// probe traces at most one slice per frame
	constexpr float kSlices = static_cast<float>(kRaysPerProbe / kSliceRays);
	const float round = std::max(settings.UpdateTime / std::max(frameTime, 1e-3f), kSlices) / DistanceRate(a_probe);
	return a_probe.lightsAt && scheduleFrame < a_probe.lightsAt + kReadbacks + static_cast<std::uint64_t>(1.25f * round);
}

void RTGI::MakeRoom(std::size_t a_count, bool a_forScreen)
{
	if (a_count <= freeProbes.size())
		return;
	// Release order: unused probes, longest unused first; for screen requests also probes that light visible ones, farthest
	// first, and finally probes that recently left the screen. Those come last because the camera may turn back, and new
	// probes take seconds to converge
	const auto recent = [&](std::uint64_t a_frame, std::uint64_t a_frames) { return a_frame + a_frames >= scheduleFrame; };
	enum Turn
	{
		kUnneeded,
		kLighting,
		kLeft
	};
	std::vector<std::tuple<Turn, double, uint>> spare;
	for (uint i = 0; i < kProbes; ++i) {
		const auto& probe = probes[i];
		if (!probe.held || probe.trial || recent(probe.seenAt, 2 * kReadbacks) || recent(probe.resetAt, 2 * kUnknownFrames) || NearEye(probe.point))
			continue;
		const bool left = probe.seenAt && clock - probe.leftAt < kTurnBackTime, lights = LightsSeen(probe);
		if (!left && !lights)
			spare.push_back({ kUnneeded, static_cast<double>(std::max({ probe.seenAt, probe.lightsAt, probe.resetAt })), i });
		else if (a_forScreen)
			spare.push_back({ left ? kLeft : kLighting, left ? probe.leftAt : DistanceRate(probe), i });
	}
	const auto wanted = std::min(a_count - freeProbes.size(), spare.size());
	std::ranges::partial_sort(spare, spare.begin() + wanted);
	for (std::size_t i = 0; i < wanted; ++i)
		Release(std::get<uint>(spare[i]));
}

void RTGI::PlaceRequested()
{
	const auto slot = scheduleFrame % kReadbacks;
	auto* context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	std::size_t forScreen = requested.size();
	// Table indices refer to other points once the window has moved
	if (requestFrames[slot] > gridMovedAt && SUCCEEDED(context->Map(requestReadbacks[slot].get(), 0, D3D11_MAP_READ, 0, &mapped))) {
		const auto* data = static_cast<const uint*>(mapped.pData);
		const auto across = [](int a_stored, int a_base, int a_ring) { return a_base + ((a_stored - a_base) & (a_ring - 1)); };
		// Screen requests come first
		for (uint list = 0; list < kRequestLists; ++list) {
			if (list == 1)
				forScreen = requested.size();
			const uint count = std::min(data[list], kMaxRequests);
			for (uint i = 0; i < count; ++i) {
				const uint place = data[kRequestLists + list * kMaxRequests + i];
				if (place >= kPlaces)
					continue;
				const bool fine = place >= kRingPlaces;
				const auto& base = fine ? fineBase : gridBase;
				const auto ring = fine ? DirectX::XMINT3{ kFineSide, kFineSide, kFineSide } : kRing;
				const int stored = static_cast<int>(fine ? place - kRingPlaces : place);
				const GridPoint point{ { across(stored % ring.x, base.x, ring.x), across(stored / ring.x % ring.y, base.y, ring.y), across(stored / (ring.x * ring.y), base.z, ring.z) }, fine };
				if (InWindow(point))
					Ask(point);
			}
		}
		context->Unmap(requestReadbacks[slot].get(), 0);
	}
	MakeRoom(forScreen, true);
	// Less often for the rays: in wide views they always request more than the pool holds
	if (scheduleFrame % kRoomForRays == 0)
		MakeRoom(requested.size(), false);
	const auto denied = [&](std::size_t a_count) { return static_cast<uint>(a_count - std::min(a_count, freeProbes.size())); };
	deniedCount = denied(forScreen);
	deniedRayCount = denied(requested.size()) - deniedCount;
	std::erase_if(pending, [&](uint a_probe) { return !probes[a_probe].pending; });
	for (const auto& point : requested) {
		isRequested[PlaceOf(point)] = false;
		Hold(point);
	}
	requested.clear();
}

bool RTGI::LightLeapt()
{
	constexpr float kLeap = 0.25f, kDay = 24.0f;  // Hours
	bool leapt = false;
	if (const auto* calendar = RE::Calendar::GetSingleton()) {
		const float hour = calendar->GetHour();
		const float passed = std::abs(hour - std::exchange(lastHour, hour));
		leapt = std::min(passed, kDay - passed) > kLeap;
	}
	// Natural weather changes fade in slowly. UpdateConstants shortens the history of the probes for them
	if (const auto* sky = globals::game::sky) {
		constexpr float kSet = 0.5f;
		leapt |= std::exchange(lastWeather, sky->currentWeather) != sky->currentWeather && sky->currentWeatherPct > kSet;
	}
	return leapt;
}

void RTGI::Schedule()
{
	traceList.clear();
	resetList.clear();
	++scheduleFrame;
	ReadEvents();

	// Whether a miss counts as sky depends on kHideSky, so stored rays are invalid when it changes
	const auto* sky = globals::game::sky;
	const bool hidden = sky && sky->flags.any(RE::Sky::Flags::kHideSky);
	const bool restart = restartProbes.exchange(false) || std::exchange(skyHidden, hidden) != hidden;
	const uint sun = InteriorSun();
	const bool relit = std::exchange(interiorSun, sun) != sun;
	if (tracker->TakeDiscontinuity() || restart || relit) {
		gridPlaced = false;
		sceneSettled = false;
		firstLight = true;
	}
	clock += RE::BSTimer::GetSingleton()->realTimeDelta;
	MoveGrid();
	Rest();
	PlaceRequested();

	// Retraces everything once the scene is complete, as earlier rays missed geometry that was still loading
	if (!sceneSettled && tracker->Settled()) {
		sceneSettled = true;
		for (uint probe = 0; probe < kProbes; ++probe)
			if (probes[probe].held)
				Queue(probe);
		for (auto& points : resting) {
			for (const auto& point : points) {
				const uint place = PlaceOf(point.first);
				table[place] = 0;
				changedPlaces.push_back(place);
			}
			points.clear();
		}
		nearStale = true;
	}
	// Bounced light comes from the probes themselves, so each round of full traces updates one more bounce
	constexpr uint kRelightRounds = 3;
	const bool leapt = LightLeapt();
	if (leapt)
		relightRounds = kRelightRounds;
	// A round ends once all probes that existed at its start are traced
	const auto waits = [&](const ProbeState& a_probe) { return a_probe.held && a_probe.resetAt < relightAt && a_probe.tracedAt < relightAt; };
	if (leapt || (relightRounds > 0 && std::ranges::none_of(probes, waits) && --relightRounds > 0)) {
		relightAt = scheduleFrame;
		for (uint probe = 0; probe < kProbes; ++probe)
			if (probes[probe].held)
				Queue(probe);
	}
	// Some probes are always pending, so arriving ends when the rest fits into one frame's budget
	if (!sceneSettled || relightRounds > 0 || pending.size() > kProbes / 4)
		arriving = true;
	else if (pending.size() <= kFirstBudget / kFirstRays)
		arriving = false;
	constexpr uint stride = kRaysPerProbe / kSliceRays;

	constexpr float kLongestFrame = 0.1f, kSmoothing = 0.05f;
	frameTime = std::lerp(frameTime, std::clamp(RE::BSTimer::GetSingleton()->realTimeDelta, 0.0f, kLongestFrame), kSmoothing);
	const float share = std::min(static_cast<float>(stride) * frameTime / settings.UpdateTime, 1.0f);
	ReadUse();
	const auto isSeen = [&](const ProbeState& a_probe) { return scheduleFrame <= a_probe.seenAt + kReadbacks || scheduleFrame < a_probe.resetAt + kUnknownFrames; };
	// Update rate: by distance, reduced for probes that are not visible, and further for those that do not light any
	// visible one. See kLightingRate, kOffscreenRate and kLeftRate
	const auto rate = [&](const ProbeState& a_probe) {
		const float distance = DistanceRate(a_probe);
		// Arms and held items read the probes around the camera but do not mark them
		if (isSeen(a_probe) || EyeDistance(a_probe) < 2.0f * (a_probe.point.fine ? kFineSpacing : kSpacing))
			return distance;
		if (LightsSeen(a_probe))
			return distance * kLightingRate;
		// What nothing ever read near the camera is mostly mid-air
		const bool spare = NearEye(a_probe.point) ? !a_probe.seenAt && !a_probe.lightsAt : a_probe.seenAt != 0;
		return distance * (spare ? kLeftRate : kOffscreenRate);
	};

	// Full traces: pending probes that are due, nearest first, within the budget. After a cell change all are due at once
	auto turn = pending.end();
	if (!arriving) {
		for (const uint index : pending)
			probes[index].due += share * rate(probes[index]);
		turn = std::ranges::partition(pending, [&](uint a_probe) { return probes[a_probe].due >= 1.0f; }).begin();
	}
	const uint count = static_cast<uint>(turn - pending.begin());
	fullCount = std::min(count, kFirstBudget * (arriving ? kArrivalBudget : 1) / kFirstRays);
	if (count > fullCount)
		std::partial_sort(pending.begin(), pending.begin() + fullCount, turn, [&](uint a_left, uint a_right) { return DistanceRate(probes[a_left]) > DistanceRate(probes[a_right]); });
	for (uint i = 0; i < fullCount; ++i) {
		auto& probe = probes[pending[i]];
		// Joins the current cycle if possible, as probes in the same cycle share their ray directions
		const uint cycle = std::max(probe.traces / stride + 1, static_cast<uint>(slicesTraced / stride));
		probe.traces = (cycle + 1) * stride;
		probe.lit = true;
		probe.tracedAt = scheduleFrame;
		probe.due = std::fmod(probe.due, 1.0f);
		traceList.push_back({ pending[i], cycle });
	}

	// Slice updates of all other probes that are due
	slicesTraced += share;
	sliceCount = 0;
	heldCount = 0;
	bool unlit = false;
	seenCount = litCount = 0;
	for (uint index = 0; index < kProbes; ++index) {
		auto& probe = probes[index];
		if (!probe.held)
			continue;
		++heldCount;
		unlit = unlit || !probe.lit;
		if (probe.pending)
			continue;
		const bool seen = isSeen(probe);
		seenCount += seen;
		litCount += !seen && LightsSeen(probe);
		probe.due += share * rate(probe);
		if (probe.due < 1.0f)
			continue;
		probe.due -= 1.0f;
		traceList.push_back({ index | (probe.traces % stride) << 24, probe.traces / stride });
		++probe.traces;
		++sliceCount;
	}
	// The first requests take a few frames to be read back
	firstLight = firstLight && (unlit || scheduleFrame < arrivedAt + 2 * kReadbacks);

	// Probes tracing the same slice share their ray directions. Grouping them makes the traversal coherent
	std::ranges::stable_sort(traceList.begin() + fullCount, traceList.end(), {}, [](const TraceEntry& a_entry) { return a_entry.probe >> 24; });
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

void RTGI::PlaceLights(std::span<const RTGIScene::LightGrid::Sphere> a_lights)
{
	if (!lightCells)
		return;
	const auto words = lightGrid.Place(a_lights);
	lightCells->UpdatePartial(words.data(), words.size_bytes());
}

void RTGI::UpdateConstants()
{
	const auto& screen = *globals::game::graphicsState;
	const auto size = Util::ConvertToDynamic({ static_cast<float>(screen.screenWidth), static_cast<float>(screen.screenHeight) }, true);
	Constants data{};
	data.gridEye = gridEye;
	data.spacing = kSpacing;
	data.gridBase = gridBase;
	data.gridCounts = gridCounts;
	data.fadeStep = arriving || firstLight ? kFadedIn : kFadeStep;
	data.fullCount = fullCount;
	data.sliceCount = sliceCount;
	data.dimensions = { static_cast<uint>(std::ceil(size.x)), static_cast<uint>(std::ceil(size.y)) };
	data.blocksX = DivideRoundUp(data.dimensions.x, kBlock);
	data.hysteresis = settings.Hysteresis;
	data.normalBias = settings.NormalBias * kUnitsPerMetre;
	data.viewBias = settings.ViewBias * kUnitsPerMetre;
	data.minFrontfaceDistance = settings.SurfaceDistance * kUnitsPerMetre;
	data.skyScale = settings.SkyIntensity;
	data.fineBase = fineBase;
	data.multiBounce = settings.MultiBounce;
	data.frame = static_cast<uint>(scheduleFrame);
	data.debugView = settings.DebugView;
	data.surfaceAmbient = SurfaceAmbient();
	data.hitAmbient = HitAmbient();
	data.bounceExponent = 1.0f / settings.DiffuseBoost;
	data.sunMode = InteriorSun();
	data.gameLight = !settings.DiffuseLight;
	// While the weather fades, the steps between two updates are too small to count as changes, and probes with a long
	// history would trail behind
	const auto* sky = globals::game::sky;
	const bool fading = sky && sky->lastWeather && sky->currentWeatherPct < 1.0f;
	constexpr float kLongestHistory = 300.0f;  // Updates
	data.longestHistory = fading ? 0.0f : kLongestHistory;
	const auto rain = RE::Precipitation::GetDirection();
	data.rainSource = { -rain.x, -rain.y, -rain.z };
	// Without a valid direction, rain falls straight down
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
	auto* sunMaps = globals::deferred->GetDirectionalShadowMap();
	const auto [lightMaps, lightMapPlaces] = globals::features::viewAtmosphere.PrepareLocalShadows(lights.loaded && lights.lights);
	context->CSSetConstantBuffers(1, 1, &lightMapPlaces);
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
		scene[5],
		lightCells->SRV(),
		nullptr,  // t25 is bound by CloudShadows::BindOcclusion below
		sunMaps,
		sunMaps ? globals::deferred->directionalShadowLights->srv.get() : nullptr,
		lightMaps,
		probeCell->SRV(),
		probeTable->srv.get()
	};
	context->CSSetShaderResources(0, kSceneViews, views.data());
	// Light Limit Fix's cached shadow maps
	const bool keptMaps = lights.loaded && lights.IsLocalShadowCacheActive() && lights.localShadowBuffer;
	const std::array<ID3D11ShaderResourceView*, 2> kept{ keptMaps ? lights.localShadowBuffer->srv.get() : nullptr, keptMaps ? lights.localShadowCache->srv.get() : nullptr };
	context->CSSetShaderResources(kKeptShadowView, static_cast<UINT>(kept.size()), kept.data());

	// Shadows and transmittance of the sun
	const auto view = [](const auto& a_texture) { return a_texture ? a_texture->srv.get() : nullptr; };
	const auto& physicalSky = globals::features::physicalSky;
	BindSunShades(view(physicalSky.texDirLightTr), view(physicalSky.texCloudShadowMean), view(physicalSky.texShadowVolume));
	auto* terrain = view(globals::features::terrainShadows.texShadowHeight);
	context->CSSetShaderResources(kTerrainView, 1, &terrain);
	if (globals::features::cloudShadows.loaded)
		globals::features::cloudShadows.BindOcclusion();
}

void RTGI::Unbind()
{
	auto* context = globals::d3d::context;
	Bind({}, {});
	ReleaseViews();
	// The passes after this one expect the cloud and terrain shadows to stay bound
	if (globals::features::cloudShadows.loaded)
		globals::features::cloudShadows.BindOcclusion();
	const std::array<ID3D11ShaderResourceView*, 2> kept{};
	context->CSSetShaderResources(kKeptShadowView, static_cast<UINT>(kept.size()), kept.data());
	BindSunShades(nullptr, nullptr, nullptr);
	ID3D11SamplerState* samplers[2]{};
	context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);
	ID3D11Buffer* constants[2]{};
	context->CSSetConstantBuffers(0, ARRAYSIZE(constants), constants);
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
	// Clears only the counters. Entries of the filter contain their frame
	const D3D11_BOX counts{ 0, 0, 0, kRequestLists * sizeof(uint), 1, 1 };
	context->UpdateSubresource(ResourceOf(requests->UAV()).get(), 0, &counts, zero, 0, 0);
	if (std::exchange(tableStale, false))
		context->ClearUnorderedAccessViewUint(probeTable->uav.get(), zero);

	ID3D11Buffer* constants = constantBuffer->CB();
	context->CSSetConstantBuffers(0, 1, &constants);
	if (!raysListed) {
		constexpr uint kGroup = 64;
		Bind({}, { rayTable->UAV() });
		Run(kListRays, "RTGI::ListRays", kRotations * kRadianceMap / kGroup);
		raysListed = true;
	}
	if (!changedPlaces.empty()) {
		constexpr uint kGroup = 64;
		// Uploads the final value of each entry, as threads write duplicates in any order
		for (std::size_t first = 0; first < changedPlaces.size(); first += kMostChanges) {
			changeList.clear();
			for (const uint place : std::span(changedPlaces).subspan(first, std::min<std::size_t>(changedPlaces.size() - first, kMostChanges)))
				changeList.push_back({ place, table[place] });
			changeList.resize(DivideRoundUp(static_cast<uint>(changeList.size()), kGroup) * kGroup, changeList.back());
			Bind({ nullptr }, {});
			tableChanges->UpdatePartial(changeList.data(), changeList.size() * sizeof(changeList[0]));
			Bind({ tableChanges->SRV() }, { probeTable->uav.get() });
			Run(kUpdateTable, "RTGI::UpdateTable", static_cast<uint>(changeList.size()) / kGroup);
		}
		changedPlaces.clear();
	}
	if (!resetList.empty()) {
		resetListBuffer->UpdatePartial(resetList.data(), resetList.size() * sizeof(resetList[0]));
		Bind({ resetListBuffer->SRV() }, { rays->UAV(), probeInfo->UAV(), probeData->UAV(), probeVariability->UAV(), probeCell->UAV() });
		Run(kReset, "RTGI::ResetProbes", static_cast<uint>(resetList.size()));
	}
	if (const uint entries = fullCount + sliceCount) {
		traceListBuffer->UpdatePartial(traceList.data(), traceList.size() * sizeof(TraceEntry));
		Bind({}, { rays->UAV(), previousRays->UAV(), probeUse->UAV(), requests->UAV() });
		BindFrame();
		constexpr uint kTraceGroup = 64, kPlaceGroup = 16;  // Mirrors TraceProbesCS.hlsl and PlaceProbesCS.hlsl
		// Each group traces one ray index of kTraceGroup probes
		Run(kTrace, "RTGI::TraceProbes", DivideRoundUp(fullCount, kTraceGroup) * kFirstRays + DivideRoundUp(sliceCount, kTraceGroup) * kSliceRays);

		Bind({}, {});
		ReleaseViews();
		// Which grid a probe belongs to. The passes below bind their other views from slot 0
		auto* cells = probeCell->SRV();
		globals::d3d::context->CSSetShaderResources(kProbeCellView, 1, &cells);
		Bind({ traceListBuffer->SRV(), rays->SRV(), previousRays->SRV() },
			{ irradianceAtlas->uav.get(), irradianceSum->uav.get(), probeInfo->UAV(), probeData->UAV(), probeVariability->UAV(), events->UAV(), broadAtlas->uav.get(), broadSum->uav.get() });
		Run(kBlendIrradiance, "RTGI::BlendIrradiance", entries);
		Bind({ traceListBuffer->SRV(), rays->SRV(), previousRays->SRV(), probeInfo->SRV() },
			{ distanceAtlas->uav.get(), distanceSum->uav.get() });
		Run(kBlendDistance, "RTGI::BlendDistance", entries);
		Bind({ traceListBuffer->SRV(), rays->SRV(), previousRays->SRV(), probeInfo->SRV(), rayTable->SRV() },
			{ radianceAtlas->uav.get() });
		Run(kBlendRadiance, "RTGI::BlendRadiance", entries);
		Bind({ traceListBuffer->SRV(), rays->SRV(), nullptr, nullptr }, { probeInfo->UAV(), probeData->UAV(), events->UAV() });
		Run(kPlace, "RTGI::PlaceProbes", DivideRoundUp(entries, kPlaceGroup));
	}
	Bind({}, {});
	const auto slot = scheduleFrame % kReadbacks;
	CopyBuffer(eventReadbacks[slot].get(), events->UAV());
	eventFrames[slot] = scheduleFrame;
}

void RTGI::FilterSky()
{
	auto* context = globals::d3d::context;
	BindFrame();
	ID3D11ShaderResourceView* none = nullptr;
	context->CSSetShaderResources(kFilteredSkyView, 1, &none);
	constexpr uint kGroup = 8;
	D3D11_TEXTURE2D_DESC sky{};
	filteredSky->resource->GetDesc(&sky);
	if (auto* shader = GetShader(kFilterSky)) {
		const bool whole = !std::exchange(skyFiltered, true) || (Works() && arriving);
		++skyFrame;
		context->CSSetShader(shader, nullptr, 0);
		globals::profiler->BeginPass("RTGI::FilterSky");
		// The sky changes slowly, so only one mip is updated per frame. After a cell change or a jump in time or
		// weather, all are updated
		for (uint mip = 0; mip < kCubeMips; ++mip) {
			if (!whole && skyFrame % kCubeMips != mip)
				continue;
			const uint groups = DivideRoundUp(std::max(sky.Width >> mip, 1u), kGroup);
			Bind({}, { filteredSkyMips[mip].get() });
			context->Dispatch(groups, groups, kCubeFaces);
		}
		globals::profiler->EndPass();
	}
}

void RTGI::UpdateFarField()
{
	constexpr uint kGroup = 8;
	Bind({}, { farFieldTexture->uav.get() });
	Run(kFarField, "RTGI::FarField", kFarFieldSide / kGroup, kFarFieldSide / kGroup, kCubeFaces);
	Bind({}, {});
	globals::d3d::context->GenerateMips(farFieldTexture->srv.get());
}

void RTGI::GatherScreen()
{
	auto* context = globals::d3d::context;
	BindFrame();
	ID3D11ShaderResourceView* none = nullptr;
	context->CSSetShaderResources(kIrradianceView, 1, &none);
	const auto size = Util::GetScreenDispatchCount(true);
	constexpr uint kGatherGroup = 64;
	Bind({ none }, { blockPixels->UAV(), probeUse->UAV(), requests->UAV() });
	Run(kSelectBlocks, "RTGI::SelectBlocks", size.x, size.y);
	if (settings.DiffuseLight) {
		Bind({ blockPixels->SRV() }, { blockSamples->UAV() });
		Run(kGatherBlocks, "RTGI::GatherBlocks", DivideRoundUp(size.x * size.y * 2, kGatherGroup));
		ClearArguments(*missedArguments);
		Bind({ blockSamples->SRV() }, { irradianceTexture->uav.get(), missedArguments->uav.get(), missedPixels->UAV() });
		Run(kUpscale, "RTGI::Upscale", size.x, size.y);
		Bind({ missedPixels->SRV(), missedArguments->srv.get() }, { irradianceTexture->uav.get(), probeUse->UAV(), requests->UAV() });
		RunIndirect(kGatherMissed, "RTGI::GatherMissed", missedArguments->resource.get());
	} else {
		const float black[4]{};
		context->ClearUnorderedAccessViewFloat(irradianceTexture->uav.get(), black);
	}
	// All rays and pixels have marked their probes
	const auto slot = scheduleFrame % kReadbacks;
	CopyBuffer(useReadbacks[slot].get(), probeUse->UAV());
	const D3D11_BOX lists{ 0, 0, 0, (kRequestLists * (1 + kMaxRequests)) * sizeof(uint), 1, 1 };
	context->CopySubresourceRegion(requestReadbacks[slot].get(), 0, 0, 0, 0, ResourceOf(requests->UAV()).get(), 0, &lists);
	requestFrames[slot] = scheduleFrame;
}

void RTGI::ClearDynamic()
{
	if (std::exchange(dynamicShown, false)) {
		const float none[4]{};
		globals::d3d::context->ClearUnorderedAccessViewFloat(reflectedDynamic->uav.get(), none);
	}
}

void RTGI::ReflectDynamic(bool a_water)
{
	const auto dynamic = tracker->DynamicViews();
	const auto scene = tracker->Views();
	const auto size = Util::GetScreenDispatchCount(true);
	auto* context = globals::d3d::context;
	ClearArguments(*dynamicArguments);
	Bind({ dynamic[0], dynamic[1] }, { dynamicHits->UAV(), dynamicArguments->uav.get() });
	Run(a_water ? kTraceWaterDynamic : kTraceDynamic, a_water ? "RTGI::TraceWaterDynamic" : "RTGI::TraceDynamic", size.x, size.y);
	Bind({ scene[0], scene[1] }, { reflectedDynamic->uav.get() });
	auto *hits = dynamicHits->SRV(), *arguments = dynamicArguments->srv.get();
	context->CSSetShaderResources(kListView, 1, &hits);
	context->CSSetShaderResources(kIrradianceView, 1, &arguments);
	RunIndirect(a_water ? kShadeWaterDynamic : kShadeDynamic, a_water ? "RTGI::ShadeWaterDynamic" : "RTGI::ShadeDynamic", dynamicArguments->resource.get());
	dynamicShown = true;
}

void RTGI::ReflectInWater()
{
	ClearDynamic();
	if (!ReflectsDynamic() || !forwardReady || !tracker->DynamicViews()[0])
		return;
	// The game runs its reflection pass without any water too. Outdoors, distant water may be missing from the scene
	if (Util::IsInterior() && !tracker->HasWater())
		return;
	auto* context = globals::d3d::context;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 3> inputs;  // Water mask, colour and depth
	for (UINT i = 0; i < inputs.size(); ++i)
		context->PSGetShaderResources(i, 1, inputs[i].put());
	BindFrame();
	auto *mask = inputs[0].get(), *color = inputs[1].get(), *depth = inputs[2].get();
	context->CSSetShaderResources(kDepthView, 1, &depth);
	context->CSSetShaderResources(kColorView, 1, &color);
	context->CSSetShaderResources(kReflectorView, 1, &mask);
	ReflectDynamic(true);
	Unbind();
	auto* reflected = reflectedDynamic->srv.get();
	context->PSSetShaderResources(kForwardDynamicView, 1, &reflected);
}

void RTGI::Prepass()
{
	UnbindForward();
	DrawOcclusion();
	// The probes are from the last frame, but positions are relative to the current camera
	const auto eye = Util::GetEyePosition();
	UpdateForward({ eye.x, eye.y, eye.z });
	BindForward();
}

void RTGI::DrawOcclusion()
{
	auto* context = globals::d3d::context;
	// Pixels of the sky stay unoccluded
	const float open[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	context->ClearUnorderedAccessViewFloat(occlusionTexture->uav.get(), open);
	// All three are requested at once. A pass that is missing would leave the filter with an old or empty input
	const std::array shadersNeeded{ GetShader(kOcclusionPrepass), GetShader(kOcclusion), GetShader(kOcclusionFilter) };
	if (!occluderTable || !settings.AmbientOcclusion || !settings.DiffuseLight || !Works() || std::ranges::contains(shadersNeeded, nullptr))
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
	constexpr uint kGroupsMerged = 2;  // The two later passes cover 16x16 pixels per group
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
	// Menus and the first person model replace the per frame constants before the debug view and the water are drawn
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
	const std::array<ID3D11ShaderResourceView*, 2> reflections{ radianceAtlas->srv.get(), farFieldTexture->srv.get() };
	const std::array<ID3D11ShaderResourceView*, 2> farViews{ filteredSky->srv.get(), broadAtlas->srv.get() };
	auto* context = globals::d3d::context;
	context->PSSetShaderResources(kForwardView, kForwardViews, views.data());
	context->PSSetShaderResources(kForwardRadianceView, static_cast<UINT>(reflections.size()), reflections.data());
	context->PSSetShaderResources(kForwardSkyView, static_cast<UINT>(farViews.size()), farViews.data());
	auto* occlusion = occlusionTexture->srv.get();
	context->PSSetShaderResources(kForwardOcclusionView, 1, &occlusion);
	auto* grid = forwardGrid->SRV();
	context->PSSetShaderResources(kForwardGridView, 1, &grid);
	auto* places = probeTable->srv.get();
	context->PSSetShaderResources(kForwardTableView, 1, &places);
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
	context->PSSetShaderResources(kForwardTableView, 1, views.data());
	context->PSSetShaderResources(kForwardDynamicView, 1, views.data());
}

void RTGI::BindCompute(bool a_bind)
{
	std::array<ID3D11ShaderResourceView*, kForwardViews> views{};
	std::array<ID3D11ShaderResourceView*, 2> reflections{};
	std::array<ID3D11ShaderResourceView*, 2> farViews{};
	ID3D11ShaderResourceView *grid = nullptr, *places = nullptr;
	if (a_bind) {
		grid = forwardGrid->SRV();
		places = probeTable->srv.get();
		views = { irradianceAtlas->srv.get(), distanceAtlas->srv.get(), probeInfo->SRV(), probeData->SRV() };
		reflections = { radianceAtlas->srv.get(), farFieldTexture->srv.get() };
		farViews = { filteredSky->srv.get(), broadAtlas->srv.get() };
	}
	auto* context = globals::d3d::context;
	context->CSSetShaderResources(kForwardView, kForwardViews, views.data());
	context->CSSetShaderResources(kForwardGridView, 1, &grid);
	context->CSSetShaderResources(kForwardTableView, 1, &places);
	context->CSSetShaderResources(kForwardRadianceView, static_cast<UINT>(reflections.size()), reflections.data());
	context->CSSetShaderResources(kForwardSkyView, static_cast<UINT>(farViews.size()), farViews.data());
}

float RTGI::HitAmbient() const
{
	return Util::IsInterior() ? settings.AmbientInterior : settings.AmbientExterior;
}

float RTGI::SurfaceAmbient() const
{
	return settings.GameAmbient ? 0.0f : HitAmbient();
}

void RTGI::WatchColors()
{
	constexpr uint kRest = 30;  // Frames without a further change, as a slider that is dragged changes its value every frame
	auto& linearLighting = globals::features::linearLighting;
	const auto& hair = globals::features::hairSpecular.settings;
	const auto colors = linearLighting.GetCommonBufferData();
	const bool linear = linearLighting.IsLinearLightingActive();
	const std::array<float, 7> now{ linear ? colors.diffuseGamma : 0.0f, linear ? colors.diffuseCurve : 0.0f, linear ? colors.diffuseWhiteReflectance : 0.0f,
		globals::features::truePBR.settings.VertexAOStrength, static_cast<float>(hair.Enabled), hair.HairSaturation, hair.BaseColorMult };
	if (const auto before = std::exchange(bakedSettings, now); before && before != now)
		bakedSettingsRest = kRest;
	else if (bakedSettingsRest && !--bakedSettingsRest)
		tracker->ForgetColors();
}

uint RTGI::InteriorSun() const
{
	return globals::state->HasDirectionalShadows() ? 0 : settings.InteriorSun;
}

void RTGI::UpdateForward(const float3& a_eye)
{
	ForwardGrid grid{};
	grid.gridEye = a_eye;
	grid.spacing = kSpacing;
	grid.gridBase = gridBase;
	grid.gridCounts = gridCounts;
	grid.fineBase = fineBase;
	grid.normalBias = settings.NormalBias * kUnitsPerMetre;
	grid.viewBias = settings.ViewBias * kUnitsPerMetre;
	grid.surfaceAmbient = SurfaceAmbient();
	grid.bouncedSun = settings.DiffuseLight && InteriorSun() != 0;
	// Other cameras, such as those of menus, may be far from the probes
	constexpr float kSamePlace = 8.0f * kUnitsPerMetre;
	grid.ready = forwardReady && float3::Distance(a_eye, gridEye) < kSamePlace;
	grid.diffuse = grid.ready && settings.DiffuseLight;
	grid.reflections = grid.ready && settings.Reflections;
	forwardGrid->Update(&grid, sizeof(grid));
}

bool RTGI::GuardScene(const std::function<void()>& a_work)
{
	try {
		a_work();
	} catch (const std::exception& error) {
		logger::error("[RTGI] Switched off: {}", error.what());
		outOfMemory = true;
		problem = Problem::kMemory;
	}
	return !outOfMemory;
}

void RTGI::DrawIrradiance()
{
	ZoneScoped;
	UnbindForward();
	problem = FindProblem();
	// The world map has a camera of its own, far from the player, and may replace the worldspace. The scene and its probes
	// stay as they are until it closes
	const bool map = MapIsOpen();
	UseGameOcclusion(!Works() || !settings.DiffuseLight || map);
	if (resetRequested.exchange(false))
		tracker->Reset();
	// While the shaders compile, the scene is already loaded
	if (!SwitchedOn() || (problem != Problem::kNone && problem != Problem::kCompiling)) {
		tracker->Stop();
	} else if (!map) {
		BindSharedConstants();
		WatchColors();
		globals::profiler->BeginPass("RTGI::Scene");
		GuardScene([&] { tracker->Update({ GetShader(kBake), GetShader(kBakeLandscape) }, wrapSampler.get()); });
		globals::profiler->EndPass();
	}
	KeepCamera();
	bool works = Works() && tracker->Ready() && !map;
	if (works) {
		const bool drawn = (settings.DebugView && settings.DebugView <= kDebugMatch) || settings.DebugView == kDebugDynamic;
		works = GuardScene([&] { tracker->Place(gridEye, { GetShader(kPoseTriangles), GetShader(kRefitNodes) }, ReflectsDynamic() || drawn); });
	}
	if (works) {
		Schedule();
		UpdateConstants();
		UpdateProbes();
		// Mirrors HasSky in Far.hlsli
		if (Util::IsInterior() || skyHidden) {
			skyFiltered = false;
			// FilterSky binds the probes for UpdateFarField otherwise
			BindFrame();
		} else {
			UpdateSky();
			FilterSky();
		}
		UpdateFarField();
		GatherScreen();
		ClearDynamic();
		if (ReflectsDynamic() && tracker->DynamicViews()[0]) {
			auto* reflectance = REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[REFLECTANCE].SRV);
			globals::d3d::context->CSSetShaderResources(kReflectorView, 1, &reflectance);
			ReflectDynamic(false);
		}
		Unbind();
	} else {
		const float black[4]{};
		globals::d3d::context->ClearUnorderedAccessViewFloat(irradianceTexture->uav.get(), black);
		// Raindrops and draws outside the world, such as menus, still read the far field, which would keep the light of
		// the last cell. Alpha is the sky's visibility
		const bool sky = !Util::IsInterior();
		const float open[4]{ 0.0f, 0.0f, 0.0f, sky ? 1.0f : 0.0f };
		globals::d3d::context->ClearUnorderedAccessViewFloat(farFieldTexture->uav.get(), open);
		globals::d3d::context->GenerateMips(farFieldTexture->srv.get());
		if (sky) {
			UpdateSky();
			UpdateConstants();
			FilterSky();
			Unbind();
		}
	}
	forwardReady = works && !firstLight;
	UpdateForward(gridEye);
	BindForward();
	if (settings.LogStatistics)
		LogStatistics();
}

void RTGI::DrawDebugView()
{
	if (!settings.DebugView || settings.DebugView >= kDebugViews || !Works() || !tracker->Ready() || MapIsOpen())
		return;
	auto* context = globals::d3d::context;
	// The main render target may still be bound, which would block the UAV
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
	// The reflection view leaves out the dynamic objects while they are not traced for reflections
	auto dynamic = settings.DebugView == kDebugReflection && !ReflectsDynamic() ? decltype(tracker->DynamicViews()){} : tracker->DynamicViews();
	context->CSSetShaderResources(kDebugDynamicView, static_cast<UINT>(dynamic.size()), dynamic.data());
	const auto size = Util::GetScreenDispatchCount(true);
	Run(kDebug, "RTGI::DebugView", size.x, size.y);
	dynamic = {};
	context->CSSetShaderResources(kDebugDynamicView, static_cast<UINT>(dynamic.size()), dynamic.data());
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
	logger::info("[RTGI] objects {} placed {} moving {} glowing {} | meshes {} triangles {} | pending {} meshes {} bakes | walk {} frames | still tree builds {} | read back {} unreadable {} corrected {} | {} MB | cpu {:.3f} ms peak {:.3f} | dynamic: {} meshes, {} posed, in {:.3f} ms | background: still tree {:.2f} ms, meshes {:.0f} ms in all",
		s.instances, s.placed, s.moving, s.glowing, s.meshes, s.triangles, s.pendingMeshes, s.pendingBakes, s.walkFrames, s.stillBuilds, s.readBack, s.unreadable, s.corrected, s.bytes >> 20, s.cpuMs, s.cpuPeakMs, s.dynamicMeshes, s.posedMeshes, s.dynamicMs, s.stillMs, s.meshMs);
	logger::info("[RTGI] probes: pending {} full {} slices {} of {} rays | in use {} of {} denied screen {} rays {} | at rest {} seen {} lighting them {} | events {} | settled {}", pending.size(), fullCount, sliceCount, kSliceRays, heldCount, kProbes, deniedCount, deniedRayCount, RestingCount(), seenCount, litCount, eventCount, sceneSettled);
	if (settings.DebugView == kDebugMatch)
		logger::info("[RTGI] pixels: match {} screen only {} traced only {} sky {}", matchCounts[0], matchCounts[1], matchCounts[2], matchCounts[3]);
}
