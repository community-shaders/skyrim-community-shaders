#include "Skylighting.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PrecipitationOcclusion.h"
#include "Snapshot/Publication.h"

#include "Deferred.h"
#include "DrawcallLimitFix.h"
#include "Features/Skylighting/ORGSkylighting.h"
#include "I18n/I18n.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/FrameClock.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"
#include "Utils/NativeHooks.h"
#include "Utils/SphericalHarmonics.h"
#include "Utils/VersionedRelocation.h"

#include <numbers>

#define I18N_KEY_PREFIX "feature.skylighting."

Skylighting::Skylighting()
{
	resets.Bind(CS::SettingRegistry::Declare("Skylighting.resets"));
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Skylighting::Settings,
	MaxZenith,
	MinDiffuseVisibility,
	MinSpecularVisibility)

void Skylighting::LoadSettings(json& o_json)
{
	settings = o_json;
	// A negative or non-finite zenith turns the probe sample disc radius into NaN
	settings.MaxZenith = std::isfinite(settings.MaxZenith) ? std::clamp(settings.MaxZenith, 0.0f, std::numbers::pi_v<float> / 2.0f) : Settings{}.MaxZenith;
}

void Skylighting::SaveSettings(json& o_json)
{
	o_json = settings;
}

void Skylighting::RestoreDefaultSettings()
{
	settings = {};
}

bool Skylighting::EnsureProbeVolumes()
{
	if (texProbeArray)
		return true;
	// Allocation runs inside the render hook: after a failure, wait before trying again rather than every frame.
	const uint frame = globals::state->frameCount;
	if (probeVolumesFailed && frame - probeVolumesFailFrame < kProbeVolumeRetryFrames)
		return false;
	D3D11_TEXTURE3D_DESC texDesc{
		.Width = probeArrayDims[0],
		.Height = probeArrayDims[1],
		.Depth = probeArrayDims[2],
		.MipLevels = 1,
		.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		.CPUAccessFlags = 0,
		.MiscFlags = 0
	};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = texDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
		.Texture3D = {
			.MostDetailedMip = 0,
			.MipLevels = texDesc.MipLevels }
	};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = texDesc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
		.Texture3D = {
			.MipSlice = 0,
			.FirstWSlice = 0,
			.WSize = texDesc.Depth }
	};

	auto create = [&](const char* a_name) {
		auto volume = std::make_unique<Texture3D>(texDesc, a_name);
		volume->CreateSRV(srvDesc);
		volume->CreateUAV(uavDesc);
		return volume;
	};

	// Readers test texProbeArray alone, so the five volumes are published together or not at all.
	std::unique_ptr<Texture3D> probeArray, accumFramesArray, probeCoverage, shadowBitmask, shadowVisibility;
	try {
		probeArray = create(ORGSkylighting::kProbeArrayId.data());

		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R8_UINT;
		accumFramesArray = create(ORGSkylighting::kAccumFramesId.data());
		// From the zenith capture.
		probeCoverage = create("Skylighting::ProbeCoverage");

		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R32_UINT;
		shadowBitmask = create(ORGSkylighting::kShadowBitmaskId.data());

		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R8_UNORM;
		shadowVisibility = create(ORGSkylighting::kShadowVisibilityId.data());
	} catch (const std::exception& e) {
		logger::error("[SKYLIGHTING] Failed to create the probe volumes ({}); retrying in {} frames", e.what(), kProbeVolumeRetryFrames);
		probeVolumesFailed = true;
		probeVolumesFailFrame = frame;
		return false;
	}
	probeVolumesFailed = false;
	texProbeArray = probeArray.release();
	texAccumFramesArray = accumFramesArray.release();
	texProbeCoverage = probeCoverage.release();
	texShadowBitmask = shadowBitmask.release();
	texShadowVisibility = shadowVisibility.release();
	ResetSkylighting();
	queuedResetSkylighting.store(true);
	return true;
}

void Skylighting::ReleaseProbeVolumes()
{
	if (!texProbeArray)
		return;
	ID3D11ShaderResourceView* nullViews[2] = {};
	auto context = globals::d3d::context;
	context->PSSetShaderResources(50, 2, nullViews);
	context->PSSetShaderResources(53, 1, nullViews);
	for (auto** volume : { &texProbeArray, &texAccumFramesArray, &texProbeCoverage, &texShadowBitmask, &texShadowVisibility }) {
		delete *volume;
		*volume = nullptr;
	}
	queuedResetSkylighting.store(true);
}

void Skylighting::ResetSkylighting()
{
	zenithValid = false;
	zenithEyePending = false;
	// Taken first: a load's end (the game thread's menu event) during this reset queues another.
	queuedResetSkylighting.store(false);

	// While the probe update runs on the render graph, the next revision gives the volumes new versions and their first run clears them.
	if (ORGSkylighting::Get().QueueReset(*this)) {
		probeGridBottomZ = -FLT_MAX;
		return;
	}

	auto context = globals::d3d::context;
	const auto uav = [](Texture3D* a_texture) -> ID3D11UnorderedAccessView* { return a_texture ? a_texture->uav.get() : nullptr; };
	auto* probeArray = uav(texProbeArray);
	auto* accumFrames = uav(texAccumFramesArray);
	auto* shadowBitmask = uav(texShadowBitmask);
	auto* shadowVisibility = uav(texShadowVisibility);
	if (!probeArray || !accumFrames || !shadowBitmask || !shadowVisibility) {
		queuedResetSkylighting.store(true);
		return;
	}

	// Unit SH (fully unoccluded), matching Skylighting::UNIT_SH; probes the occlusion map does not reach would otherwise keep the previous location's values
	const float unitSH[4] = { std::sqrt(4.0f * std::numbers::pi_v<float>), 0.0f, 0.0f, 0.0f };
	context->ClearUnorderedAccessViewFloat(probeArray, unitSH);

	// ClearUnorderedAccessViewUint always reads four values
	const UINT clr[4] = { 0, 0, 0, 0 };
	context->ClearUnorderedAccessViewUint(accumFrames, clr);
	if (texProbeCoverage) {
		const UINT unknownCoverage[4] = { COVERAGE_UNKNOWN, COVERAGE_UNKNOWN, COVERAGE_UNKNOWN, COVERAGE_UNKNOWN };
		context->ClearUnorderedAccessViewUint(texProbeCoverage->uav.get(), unknownCoverage);
	}
	// All 32 history bits lit, so a reset does not fade in from black while the history refills
	const UINT litHistory[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
	context->ClearUnorderedAccessViewUint(shadowBitmask, litHistory);

	float clrf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	context->ClearUnorderedAccessViewFloat(shadowVisibility, clrf);

	// Grid bottom is stale until the next in-world buffer update, so don't cull this frame
	probeGridBottomZ = -FLT_MAX;
}

void Skylighting::DrawSettings()
{
	ImGui::Text("%s", T(TKEY("min_visibility_desc"), "Minimum visibility values. Diffuse darkens objects. Specular removes the sky from reflections."));
	ImGui::SliderFloat(T(TKEY("diffuse_min_visibility"), "Diffuse Min Visibility"), &settings.MinDiffuseVisibility, 0.01f, 1.f, "%.2f");
	ImGui::SliderFloat(T(TKEY("specular_min_visibility"), "Specular Min Visibility"), &settings.MinSpecularVisibility, 0.01f, 1.f, "%.2f");

	ImGui::Separator();

	if (Util::Button(T(TKEY("rebuild"), "Rebuild Skylighting")))
		ResetSkylighting();

	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("rebuild_tooltip"), "Changes below require rebuilding, a loading screen, or moving away from the current location to apply."));

	ImGui::SliderAngle(T(TKEY("max_zenith"), "Max Zenith Angle"), &settings.MaxZenith, 0, 90, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("max_zenith_tooltip"), "Smaller angles creates more focused top-down shadow."));
}

void Skylighting::SetupResources()
{
	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	auto device = globals::d3d::device;

	{
		auto& precipitationOcclusion = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};

		REX::W32::AsReal(precipitationOcclusion.texture)->GetDesc(&texDesc);
		REX::W32::AsReal(precipitationOcclusion.depthSRV)->GetDesc(&srvDesc);
		REX::W32::AsReal(precipitationOcclusion.views[0])->GetDesc(&dsvDesc);

		// In graph mode a graph-owned map exported to D3D11, else a D3D11 texture.
		texOcclusion = ORGSkylighting::Get().MakeOcclusionMap(texDesc, srvDesc.Format, dsvDesc.Format);
		if (!texOcclusion) {
			texOcclusion = new Texture2D(texDesc, "Skylighting::Occlusion");
			texOcclusion->CreateSRV(srvDesc);
			texOcclusion->CreateDSV(dsvDesc);
		}

		// With the occlusion twin, the graph copies the zenith capture into a graph texture.
		texZenithOcclusion = ORGSkylighting::Get().MakeZenithMap();
		if (!texZenithOcclusion) {
			texZenithOcclusion = new Texture2D(texDesc, "Skylighting::ZenithOcclusion");
			texZenithOcclusion->CreateSRV(srvDesc);
			texZenithOcclusion->CreateDSV(dsvDesc);
		}
	}

	// In graph mode the render graph owns the volumes. Outside it Prepass makes the D3D11 ones on the first exterior frame.
	std::ignore = ORGSkylighting::Get().Setup(*this);

	{
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;  // Use comparison filtering
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;               // Address mode (Clamp for shadow maps)
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;  // Comparison function
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, comparisonSampler.put()));
		Util::SetResourceName(comparisonSampler.get(), "Skylighting::ComparisonSampler");
	}

	CompileComputeShaders();
}

bool Skylighting::UpdateProbesOnGraph()
{
	return ORGSkylighting::Get().Update(*this);
}

ID3D11ShaderResourceView* Skylighting::ProbeArraySRV() const
{
	const auto& graph = ORGSkylighting::Get();
	if (graph.IsActive())
		return graph.SRV(ORGSkylighting::Volume::ProbeArray);
	return texProbeArray ? texProbeArray->srv.get() : nullptr;
}

ID3D11ShaderResourceView* Skylighting::ShadowVisibilitySRV() const
{
	const auto& graph = ORGSkylighting::Get();
	if (graph.IsActive())
		return graph.SRV(ORGSkylighting::Volume::ShadowVisibility);
	return texShadowVisibility ? texShadowVisibility->srv.get() : nullptr;
}

ID3D11ShaderResourceView* Skylighting::ProbeCoverageSRV() const
{
	const auto& graph = ORGSkylighting::Get();
	if (graph.IsActive())
		return graph.SRV(ORGSkylighting::Volume::Coverage);
	return texProbeCoverage ? texProbeCoverage->srv.get() : nullptr;
}

ID3D11ShaderResourceView* Skylighting::ZenithSRV() const
{
	return texZenithOcclusion ? texZenithOcclusion->srv.get() : nullptr;
}

void Skylighting::ClearShaderCache()
{
	static const std::vector<winrt::com_ptr<ID3D11ComputeShader>*> shaderPtrs = {
		&probeUpdateCompute
	};

	for (auto shader : shaderPtrs)
		*shader = nullptr;

	CompileComputeShaders();
}

void Skylighting::CompileComputeShaders()
{
	// The graph updates the probes in graph mode, so the D3D11 shader is not needed.
	if (RenderGraph::Engine::GraphMode())
		return;

	struct ShaderCompileInfo
	{
		winrt::com_ptr<ID3D11ComputeShader>* programPtr;
		std::string_view filename;
		std::vector<std::pair<const char*, const char*>> defines;
	};

	std::vector<ShaderCompileInfo>
		shaderInfos = {
			{ &probeUpdateCompute, "UpdateProbesCS.hlsl", {} },
		};

	for (auto& info : shaderInfos) {
		auto path = std::filesystem::path("Data\\Shaders\\Skylighting") / info.filename;
		if (auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), info.defines, "cs_5_0")))
			info.programPtr->attach(rawPtr);
	}
}

Skylighting::SkylightingCB Skylighting::GetCommonBufferData(bool a_inWorld)
{
	if (!a_inWorld)
		return Skylighting::SkylightingCB{};

	if (globals::state->isMapMenuOpen)
		return Skylighting::SkylightingCB{};

	auto eyePosNI = Util::GetEyePosition();
	auto eyePos = float3{ eyePosNI.x, eyePosNI.y, eyePosNI.z };

	if (zenithEyePending) {
		zenithEyePos = eyePos;
		zenithValid = true;
		zenithEyePending = false;
	}

	float3 cellSize = {
		occlusionDistance / probeArrayDims[0],
		occlusionDistance / probeArrayDims[1],
		occlusionDistance * .5f / probeArrayDims[2]
	};
	auto cellID = eyePos / cellSize;
	cellID = float3{ round(cellID.x), round(cellID.y), round(cellID.z) };
	auto cellOrigin = cellID * cellSize;
	probeGridBottomZ = ProbeGridBottomZ(eyePos.z);
	gridCell = cellID;
	// Probes that came into the grid since the last update hold another place's data. The margin marks them as invalid by how far the
	// grid moved, which works only below the grid's size: after a longer jump no probe is valid, as a margin of the whole grid says.
	// The same after a stay without a sky, where the probes are not updated: the grid may come back near where it was, in another world.
	const float3 moved = updatedGridCell - cellID;
	const std::array<int, 3> dims{ static_cast<int>(probeArrayDims[0]), static_cast<int>(probeArrayDims[1]), static_cast<int>(probeArrayDims[2]) };
	const bool left = probesStale || std::abs(moved.x) >= dims[0] || std::abs(moved.y) >= dims[1] || std::abs(moved.z) >= dims[2];
	const std::array<int, 3> margin = left ? dims : std::array<int, 3>{ static_cast<int>(moved.x), static_cast<int>(moved.y), static_cast<int>(moved.z) };

	return {
		.OcclusionViewProj = OcclusionTransform,
		.ZenithViewProj = ZenithTransform,
		.OcclusionSHBasis4Pi = OcclusionSHBasis4Pi,
		.PosOffset = cellOrigin - eyePos,
		.ArrayOrigin = {
			((int)cellID.x - probeArrayDims[0] / 2) % probeArrayDims[0],
			((int)cellID.y - probeArrayDims[1] / 2) % probeArrayDims[1],
			((int)cellID.z - probeArrayDims[2] / 2) % probeArrayDims[2] },
		.ValidMargin = { margin[0], margin[1], margin[2] },
		.ZenithOffset = eyePos - zenithEyePos,
		// False once Skylighting is switched off live: its capture is no longer bound for the shaders that read it
		.ZenithValid = loaded && zenithValid,
		.MinDiffuseVisibility = settings.MinDiffuseVisibility,
		.MinSpecularVisibility = settings.MinSpecularVisibility,
		.AccumulateOcclusion = !zenithFrame
	};
}

void Skylighting::Prepass()
{
	if (globals::state->isMapMenuOpen)
		return;

	// Shaders return unit SH inside interior cells (SharedData::InInterior), so the D3D11 probe volumes are freed after a
	// short stay indoors and recreated, cleared and rebuilt on the first exterior frame. The graph's volumes stay.
	if (!ORGSkylighting::Get().IsActive()) {
		const bool interiorCell = Util::IsInterior();
		interiorFrames = interiorCell ? interiorFrames + 1 : 0;
		if (interiorFrames > kReleaseInteriorFrames)
			ReleaseProbeVolumes();
		else if (!interiorCell)
			EnsureProbeVolumes();
	}

	// Without a sky every reader takes unit SH and full visibility (SharedData::InInterior), though an interior cell that shows its
	// sky has a full one. The probes keep the place outside until the next update there.
	const bool read = !Util::IsInterior();
	if (!read)
		probesStale = true;

	// Probes update under a full sky only, as the capture found it.
	const bool volumes = ProbeArraySRV() != nullptr;
	if (!Snapshot::Core().fullSky || !volumes) {
		// D3D11 volumes recreated this frame are not bound yet: bind them even when the probes are not updated.
		if (volumes && !ORGSkylighting::Get().IsActive())
			BindProbeVolumes();
		return;
	}

	if (!read) {
		ORGSkylighting::Get().ClearFirstMap();
		BindProbeVolumes();
		return;
	}

	CS_GPU_ZONE(globals::state->tracyCtx, "Skylighting - Update Probes");

	auto context = globals::d3d::context;

	if (!UpdateProbesOnGraph()) {
		auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		auto& esramDepthStencil = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM];

		std::array<ID3D11ShaderResourceView*, 5> srvs = {
			texOcclusion->srv.get(),
			shadowCascadeSRV ? shadowCascadeSRV : nullptr,
			shadowCascadeSRV ? globals::deferred->directionalShadowLights->srv.get() : nullptr,
			// Engine target fields can be tripwire handles: DXVK takes the wrapped object.
			shadowCascadeSRV ? RenderGraph::Engine::Tripwire::Unwrap(esramDepthStencil.depthSRV) : nullptr,
			texZenithOcclusion->srv.get()
		};
		std::array<ID3D11UnorderedAccessView*, 5> uavs = {
			texProbeArray->uav.get(),
			texAccumFramesArray->uav.get(),
			texShadowBitmask->uav.get(),
			texShadowVisibility->uav.get(),
			texProbeCoverage->uav.get()
		};
		std::array<ID3D11SamplerState*, 1> samplers = {
			comparisonSampler.get()
		};

		// Update probe array (skipped if the compute shader failed to compile)
		if (probeUpdateCompute) {
			context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
			context->CSSetShader(probeUpdateCompute.get(), nullptr, 0);
			globals::profiler->BeginPass("Skylighting::ProbeUpdate");
			context->Dispatch((probeArrayDims[0] + 7u) >> 3, (probeArrayDims[1] + 7u) >> 3, probeArrayDims[2]);
			globals::profiler->EndPass();
			NoteProbesUpdated();
		}

		// Reset
		{
			srvs.fill(nullptr);
			uavs.fill(nullptr);
			samplers.fill(nullptr);

			context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
			context->CSSetShader(nullptr, nullptr, 0);
		}
	}

	BindProbeVolumes();
}

void Skylighting::BindProbeVolumes()
{
	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* srv = ProbeArraySRV();
	context->PSSetShaderResources(50, 1, &srv);

	srv = ShadowVisibilitySRV();
	context->PSSetShaderResources(53, 1, &srv);

	std::array<ID3D11ShaderResourceView*, 2> coverageSrvs = { ProbeCoverageSRV(), ZenithSRV() };
	context->PSSetShaderResources(51, (uint)coverageSrvs.size(), coverageSrvs.data());
}

void Skylighting::PostPostLoad()
{
	logger::info("[SKYLIGHTING] Hooking BSLightingShaderProperty::GetPrecipitationOcclusionMapRenderPassesImp");
	stl::write_vfunc<0x2D, BSLightingShaderProperty_GetPrecipitationOcclusionMapRenderPassesImpl>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_thunk_call<Main_Precipitation_RenderOcclusion>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x3A1, 0x3A1, 0x3BF));
	NativeHooks::Reached<Main_Precipitation_RenderOcclusion>();

	stl::write_thunk_call<SetViewFrustum>(REL::RelocationID(25643, 26185).address() + REL::Relocate(0x5D9, 0x59D));

	BSShaderAccumulator_StartGroupingAlphas::GrowPool();
	stl::write_vfunc<0x28, BSShaderAccumulator_StartGroupingAlphas>(RE::VTABLE_BSShaderAccumulator[0]);
	NativeHooks::ReplacedBy<BSLightingShaderProperty_GetPrecipitationOcclusionMapRenderPassesImpl, SetViewFrustum>("the occlusion maps (Features/OcclusionMaps)");
	NativeHooks::NotNeeded<BSShaderAccumulator_StartGroupingAlphas>("nothing fills the engine's alpha group pool");

	MenuOpenCloseEventHandler::Register();
}

//////////////////////////////////////////////////////////////

struct BSParticleShaderRainEmitter
{
	void* vftable_BSParticleShaderRainEmitter_0;
	char _pad_8[4056];
};

enum class ShaderTechnique
{
	// Sky
	SkySunOcclude = 0x2,

	// Grass
	GrassNoAlphaDirOnlyFlatLit = 0x3,
	GrassNoAlphaDirOnlyFlatLitSlope = 0x5,
	GrassNoAlphaDirOnlyVertLitSlope = 0x6,
	GrassNoAlphaDirOnlyFlatLitBillboard = 0x13,
	GrassNoAlphaDirOnlyFlatLitSlopeBillboard = 0x14,

	// Utility
	UtilityGeneralStart = 0x2B,

	// Effect
	EffectGeneralStart = 0x4000002C,

	// Lighting
	LightingGeneralStart = 0x4800002D,

	// DistantTree
	DistantTreeDistantTreeBlock = 0x5C00002E,
	DistantTreeDepth = 0x5C00002F,

	// Grass
	GrassDirOnlyFlatLit = 0x5C000030,
	GrassDirOnlyFlatLitSlope = 0x5C000032,
	GrassDirOnlyVertLitSlope = 0x5C000033,
	GrassDirOnlyFlatLitBillboard = 0x5C000040,
	GrassDirOnlyFlatLitSlopeBillboard = 0x5C000041,
	GrassRenderDepth = 0x5C00005C,

	// Sky
	SkySky = 0x5C00005E,
	SkyMoonAndStarsMask = 0x5C00005F,
	SkyStars = 0x5C000060,
	SkyTexture = 0x5C000061,
	SkyClouds = 0x5C000062,
	SkyCloudsLerp = 0x5C000063,
	SkyCloudsFade = 0x5C000064,

	// Particle
	ParticleParticles = 0x5C000065,
	ParticleParticlesGryColorAlpha = 0x5C000066,
	ParticleParticlesGryColor = 0x5C000067,
	ParticleParticlesGryAlpha = 0x5C000068,
	ParticleEnvCubeSnow = 0x5C000069,
	ParticleEnvCubeRain = 0x5C00006A,

	// Water
	WaterSimple = 0x5C00006B,
	WaterSimpleVc = 0x5C00006C,
	WaterStencil = 0x5C00006D,
	WaterStencilVc = 0x5C00006E,
	WaterDisplacementStencil = 0x5C00006F,
	WaterDisplacementStencilVc = 0x5C000070,
	WaterGeneralStart = 0x5C000071,

	// Sky
	SkySunGlare = 0x5C006072,

	// BloodSplater
	BloodSplaterFlare = 0x5C006073,
	BloodSplaterSplatter = 0x5C006074,
};

//////////////////////////////////////////////////////////////

std::uint32_t Skylighting::OcclusionTechnique(const RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, bool a_skylighting, bool a_ignoreRadius)
{
	using enum RE::BSShaderProperty::EShaderPropertyFlag;
	using enum RE::BSUtilityShader::Flags;

	if (!a_property || !a_geometry)
		return 0;
	if (a_skylighting) {
		if (a_property->flags.any(kSkinned) && a_property->flags.none(kTreeAnim))
			return 0;
	} else {
		if (a_property->flags.any(kSkinned))
			return 0;
	}

	constexpr float minOccluderRadius = 32.0f;
	const bool validOccluder = a_property->flags.any(kZBufferWrite) &&
		a_property->flags.none(kRefraction, kTempRefraction, kLODLandscape, kEyeReflect, kDecal, kDynamicDecal) &&
		(a_skylighting || a_property->flags.none(kMultiTextureLandscape, kNoLODLandBlend));
	if (!validOccluder || (!a_ignoreRadius && !(a_geometry->worldBound.radius > minOccluderRadius)))
		return 0;

	if (a_skylighting) {
		// Only occluders above a probe lie on its ray to the sky
		const auto& skylighting = globals::features::skylighting;
		if (a_geometry->worldBound.center.z + a_geometry->worldBound.radius < skylighting.probeGridBottomZ - OCCLUSION_BELOW_GRID_MARGIN)
			return 0;

		if (a_geometry->GetUserData()) {
			RE::BSFadeNode* fadeNode = nullptr;

			RE::NiNode* parent = a_geometry->parent;
			while (parent && !fadeNode) {
				fadeNode = parent->AsFadeNode();
				parent = parent->parent;
			}

			if (fadeNode) {
				static const RE::BSFixedString bsxKey{ "BSX" };
				if (auto extraData = fadeNode->GetExtraData(bsxKey)) {
					auto bsxFlags = (RE::BSXFlags*)extraData;
					auto value = static_cast<int32_t>(bsxFlags->value);

					if (value & (static_cast<int32_t>(RE::BSXFlags::Flag::kRagdoll) |
									static_cast<int32_t>(RE::BSXFlags::Flag::kDynamic) |
									static_cast<int32_t>(RE::BSXFlags::Flag::kAddon) |
									static_cast<int32_t>(RE::BSXFlags::Flag::kNeedsTransformUpdate) |
									static_cast<int32_t>(RE::BSXFlags::Flag::kMagicShaderParticles) |
									static_cast<int32_t>(RE::BSXFlags::Flag::kLights) |
									static_cast<int32_t>(RE::BSXFlags::Flag::kBreakable) |
									static_cast<int32_t>(RE::BSXFlags::Flag::kSearchedBreakable))) {
						return 0;
					}
				}
			}
		}
	}

	stl::enumeration<RE::BSUtilityShader::Flags> technique;
	technique.set(RenderDepth);

	if (a_property->flags.any(kVertexColors)) {
		technique.set(Vc);
	}

	const auto alphaProperty = static_cast<RE::NiAlphaProperty*>(a_geometry->GetGeometryRuntimeData().alphaProperty.get());
	if (alphaProperty && alphaProperty->GetAlphaTesting()) {
		technique.set(Texture);
		technique.set(AlphaTest);
	}

	if (a_property->flags.any(kLODObjects, kHDLODObjects)) {
		technique.set(LodObject);
	}

	if (a_property->flags.any(kTreeAnim)) {
		technique.set(TreeAnim);
	}
	return technique.underlying();
}

RE::BSShaderProperty::RenderPassArray* Skylighting::BSLightingShaderProperty_GetPrecipitationOcclusionMapRenderPassesImpl::thunk(
	RE::BSLightingShaderProperty* property,
	RE::BSGeometry* geometry,
	[[maybe_unused]] uint32_t renderMode,
	[[maybe_unused]] RE::BSGraphics::BSShaderAccumulator* accumulator)
{
	auto& skylighting = globals::features::skylighting;

	auto batch = accumulator->GetRuntimeData().batchRenderer;
	batch->geometryGroups[14]->flags &= ~1;

	auto* precipitationOcclusionMapRenderPassList = &property->occlusionPasses;

	precipitationOcclusionMapRenderPassList->Clear();
	if (const auto technique = OcclusionTechnique(property, geometry, skylighting.inOcclusion)) {
		precipitationOcclusionMapRenderPassList->EmplacePass(
			CS_ENGINE_READ(Shaders, CapturePoint, globals::game::utilityShader),
			property,
			geometry,
			technique + static_cast<uint32_t>(ShaderTechnique::UtilityGeneralStart));
	}
	return precipitationOcclusionMapRenderPassList;
}

void Skylighting::QuarterFrustum(RE::NiFrustum& a_frustum)
{
	const uint corner = globals::features::skylighting.frameCount % 4;
	const float frustumSize = a_frustum.fTop;
	a_frustum.fBottom = (corner == 0 || corner == 1) ? -frustumSize : 0.0f;
	a_frustum.fLeft = (corner == 0 || corner == 2) ? -frustumSize : 0.0f;
	a_frustum.fRight = (corner == 1 || corner == 3) ? frustumSize : 0.0f;
	a_frustum.fTop = (corner == 2 || corner == 3) ? frustumSize : 0.0f;
}

void Skylighting::SetViewFrustum::thunk(RE::NiCamera* a_camera, RE::NiFrustum* a_frustum)
{
	auto& skylighting = globals::features::skylighting;
	if (skylighting.inOcclusion && !skylighting.zenithFrame)
		QuarterFrustum(*a_frustum);
	func(a_camera, a_frustum);
}

float Skylighting::ProbeGridBottomZ(float a_eyeZ) const
{
	const float cellSizeZ = occlusionDistance * .5f / probeArrayDims[2];
	return round(a_eyeZ / cellSizeZ) * cellSizeZ - cellSizeZ * probeArrayDims[2] * .5f;
}

void Skylighting::BeginOcclusionFrame()
{
	const auto frame = RenderGraph::FrameClock::BeginFrame();
	if (occlusionFrame == frame)
		return;
	occlusionFrame = frame;

	if (queuedResetSkylighting)
		ResetSkylighting();

	frameCount++;
	// Every ZENITH_INTERVAL-th capture looks straight down instead, where RenderSkyOcclusionMap can take it.
	zenithDue = frameCount % ZENITH_INTERVAL == 0;
	zenithFrame = false;

	float2 vPoint;
	{
		constexpr float rcpRandMax = 1.f / RAND_MAX;
		static int randSeed = std::rand();
		static uint randFrameCount = 0;

		// r2 sequence
		vPoint = float2(randSeed * rcpRandMax) + (float)randFrameCount * float2(0.245122333753f, 0.430159709002f);
		vPoint.x -= static_cast<unsigned long long>(vPoint.x);
		vPoint.y -= static_cast<unsigned long long>(vPoint.y);

		randFrameCount++;
		if (randFrameCount == 1000) {
			randFrameCount = 0;
			randSeed = std::rand();
		}

		// disc transformation
		vPoint.x = sqrt(vPoint.x) * sin(settings.MaxZenith);
		vPoint.y *= 6.28318530718f;

		vPoint = float2{ vPoint.x * cos(vPoint.y), vPoint.x * sin(vPoint.y) };
	}

	occlusionDirection = -float3{ vPoint.x, vPoint.y, sqrt(1 - vPoint.LengthSquared()) };
	occlusionDirection.Normalize();
}

Skylighting::SkyMapSample Skylighting::BeginSkyMap(bool a_zenithReady)
{
	zenithFrame = zenithDue && a_zenithReady;
	// Straight down for the zenith capture, else the frame's sky direction, whichever point sets up the map.
	return { zenithFrame ? float3{ 0.0f, 0.0f, -1.0f } : occlusionDirection, zenithFrame ? ZENITH_OCCLUSION_EXTENT : occlusionDistance };
}

void Skylighting::KeepSkyProjection(const REX::W32::XMFLOAT4X4& a_projection)
{
	if (zenithFrame) {
		ZenithTransform = a_projection;
		zenithEyePending = true;
		return;
	}
	// Every probe needs this same basis, so it is evaluated once per capture.
	const auto basis = SphericalHarmonics::Scale(SphericalHarmonics::Evaluate(-occlusionDirection), 4.0f * std::numbers::pi_v<float>);  // 4 pi from Monte Carlo
	OcclusionSHBasis4Pi = float4{ basis.c0, basis.c1[0], basis.c1[1], basis.c1[2] };
	OcclusionTransform = a_projection;
}

void Skylighting::PlaceSkyOcclusionMap()
{
	ZoneScopedN("Skylighting - Setup Projection");
	// The zenith capture goes into texOcclusion as well, and the graph copies it.
	const auto sample = BeginSkyMap(ORGSkylighting::Get().ZenithReady());
	const auto* block = Snapshot::PrecipitationOcclusion::Current();
	const auto& drawn = Snapshot::FrameCamera::View();
	if (!block || !block->mask.valid || !drawn.valid)
		return;
	// The engine's ComputeProjection reads the camera's previous forward. A sample is placed from its own direction alone.
	const RE::NiPoint3 forward{ sample.direction.x, sample.direction.y, sample.direction.z };
	// Placed at the drawn eye, which the probes' positions are relative to (Util::GetEyePosition), ahead along the drawn camera's
	// forward: late look and the presentation blend move both off the game camera's.
	auto eye = Snapshot::PrecipitationOcclusion::EyeOf(drawn);
	eye.position = Snapshot::FrameCamera::DrawnEye();
	const Snapshot::PrecipitationOcclusion::ProjectionInputs inputs{ forward, sample.cubeSize, forward, eye, block->fixed };
	occlusionCamera = Snapshot::PrecipitationOcclusion::Compute(inputs, zenithFrame ? nullptr : &QuarterFrustum);
	globals::features::drawcallLimitFix.OcclusionView(DrawcallLimitFix::kSkyOcclusion);
	const auto projection = Snapshot::PrecipitationOcclusion::Projection(occlusionCamera, inputs.eye.position);
	REX::W32::XMFLOAT4X4 transform;
	static_assert(sizeof(transform) == sizeof(projection));
	std::memcpy(&transform, projection.data(), sizeof(transform));
	KeepSkyProjection(transform);
}

void Skylighting::RenderSkyOcclusionMap(RE::Precipitation* a_precip)
{
	[[maybe_unused]] auto state = globals::state;  // Tracy only

	const auto sample = BeginSkyMap(texZenithOcclusion != nullptr);

	auto* precipitation = &CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];
	const RE::BSGraphics::DepthStencilData precipitationCopy = *precipitation;
	auto* target = zenithFrame ? texZenithOcclusion : texOcclusion;

	if (zenithFrame) {
		// Bound to pixel shaders since the last Prepass; unbind before writing it as depth
		ID3D11ShaderResourceView* nullSrv = nullptr;
		globals::d3d::context->PSSetShaderResources(52, 1, &nullSrv);
	}
	precipitation->depthSRV = REX::W32::AsW32(target->srv.get());
	precipitation->texture = REX::W32::AsW32(target->resource.get());
	precipitation->views[0] = REX::W32::AsW32(target->dsv.get());

	static float& PrecipitationShaderCubeSize = (*(float*)REL::RelocationID(515451, 401590).address());
	float originalPrecipitationShaderCubeSize = PrecipitationShaderCubeSize;

	static RE::NiPoint3& PrecipitationShaderDirection = (*(RE::NiPoint3*)REL::RelocationID(515509, 401648).address());
	RE::NiPoint3 originalParticleShaderDirection = PrecipitationShaderDirection;

	inOcclusion = true;
	PrecipitationShaderCubeSize = sample.cubeSize;

	float originaLastCubeSize = a_precip->lastCubeSize;
	a_precip->lastCubeSize = PrecipitationShaderCubeSize;

	PrecipitationShaderDirection = { sample.direction.x, sample.direction.y, sample.direction.z };

	static REL::Relocation<void(RE::Precipitation*, RE::NiPointer<RE::NiCamera>)> _computeProjection{ REL::RelocationID(25643, 26185) };
	{
		ZoneScopedN("Skylighting - Setup Projection");
		_computeProjection(a_precip, a_precip->occlusionData.camera);
		a_precip->SetupMask();
	}

	BSParticleShaderRainEmitter* rain = new BSParticleShaderRainEmitter;
	{
		CS_GPU_ZONE(state->tracyCtx, "Skylighting - Render Height Map");
		globals::profiler->BeginPass("Skylighting::OcclusionMask");
		a_precip->RenderMask((RE::BSParticleShaderRainEmitter*)rain);
		globals::profiler->EndPass();
	}
	inOcclusion = false;

	KeepSkyProjection(((RE::BSParticleShaderRainEmitter*)rain)->occlusionProjection);

	delete rain;

	PrecipitationShaderCubeSize = originalPrecipitationShaderCubeSize;
	a_precip->lastCubeSize = originaLastCubeSize;

	PrecipitationShaderDirection = originalParticleShaderDirection;

	*precipitation = precipitationCopy;

	{
		ZoneScopedN("Skylighting - Restore Projection");
		_computeProjection(a_precip, a_precip->occlusionData.camera);
	}
}

void Skylighting::RenderOcclusionAtShadowMaps()
{
	auto& dclf = globals::features::drawcallLimitFix;
	if (!loaded || !RenderGraph::Engine::GraphMode() || !globals::shaderCache->IsEnabled() || Util::IsInterior())
		return;
	const auto* block = Snapshot::PrecipitationOcclusion::Current();
	if (!block || !block->precipitation)
		return;
	ZoneScoped;

	BeginOcclusionFrame();
	// The maps DCLF draws in this frame's shadow epoch. The capture placed the mask's camera, so only DCLF's view of it is left.
	const bool precipitationMask = block->object && dclf.OcclusionReady(DrawcallLimitFix::kPrecipitationOcclusion);
	const bool skyMap = dclf.OcclusionReady(DrawcallLimitFix::kSkyOcclusion);
	if (precipitationMask)
		dclf.OcclusionView(DrawcallLimitFix::kPrecipitationOcclusion);
	if (skyMap)
		PlaceSkyOcclusionMap();
}

void Skylighting::RenderOcclusion()
{
	ZoneScopedS(8);
	auto state = globals::state;
	auto& dclf = globals::features::drawcallLimitFix;

	// Drawcall Limit Fix drew the maps in its shadow epoch (RenderOcclusionAtShadowMaps). One it did not draw holds no occluders, and
	// the sky map's projection still goes with the frame's sample.
	if (RenderGraph::Engine::GraphMode()) {
		const auto* block = Snapshot::PrecipitationOcclusion::Current();
		if (!block || !block->precipitation || Util::IsInterior())
			return;
		BeginOcclusionFrame();
		if (block->object)
			(void)dclf.OcclusionDrawn(DrawcallLimitFix::kPrecipitationOcclusion);
		if (!dclf.OcclusionDrawn(DrawcallLimitFix::kSkyOcclusion))
			PlaceSkyOcclusionMap();
		return;
	}

	if (!globals::shaderCache->IsEnabled()) {
		CS_GPU_ZONE(globals::state->tracyCtx, "Precipitation Mask");
		state->BeginPerfEvent("Precipitation Mask");
		Main_Precipitation_RenderOcclusion::func();
		state->EndPerfEvent();
		return;
	}

	auto* sky = CS_ENGINE_READ(Sky, RecordTime, globals::game::sky);
	if (!sky || Util::IsInterior())
		return;

	BeginOcclusionFrame();

	auto* precip = sky->precip;

	{
		CS_GPU_ZONE(globals::state->tracyCtx, "Precipitation Mask");
		state->BeginPerfEvent("Precipitation Mask");

		auto precipObject = precip->currentPrecip;
		if (!precipObject) {
			precipObject = precip->lastPrecip;
		}
		if (precipObject) {
			precip->SetupMask();
			auto* particleShaderProperty = netimmerse_cast<RE::BSParticleShaderProperty*>(precipObject->GetGeometryRuntimeData().shaderProperty.get());
			auto* rain = (RE::BSParticleShaderRainEmitter*)(particleShaderProperty->particleEmitter);

			globals::profiler->BeginPass("Skylighting::PrecipMask");
			precip->RenderMask(rain);
			globals::profiler->EndPass();
		}

		state->EndPerfEvent();
	}

	{
		CS_GPU_ZONE(globals::state->tracyCtx, "Skylighting Mask");
		state->BeginPerfEvent("Skylighting Mask");

		RenderSkyOcclusionMap(precip);

		state->EndPerfEvent();
	}
}

void Skylighting::CaptureShadowCascadeSRV(ID3D11ShaderResourceView* a_shadowMap)
{
	ID3D11ShaderResourceView* srv = a_shadowMap;
	if (srv)
		srv->AddRef();
	if (shadowCascadeSRV)
		shadowCascadeSRV->Release();
	shadowCascadeSRV = srv;
}

void Skylighting::Main_Precipitation_RenderOcclusion::thunk()
{
	NativeHooks::Fired<Main_Precipitation_RenderOcclusion>();
	globals::features::skylighting.RenderOcclusion();
}

void Skylighting::BSShaderAccumulator_StartGroupingAlphas::GrowPool()
{
	// The pool base is only addressed by `lea reg, [rip + disp32]` in these functions (sort, allocate, peek, render)
	constexpr std::size_t SCAN_BYTES = 0x100;
	constexpr std::size_t LEA_SIZE = 7;
	constexpr std::size_t LEA_DISP_OFFSET = 3;
	constexpr std::size_t POOL_REFERENCES = 5;

	const std::uintptr_t vanillaPool = REL::RelocationID(528327, 415278).address();
	std::set<std::uintptr_t> leaSites;  // scan windows can overlap adjacent functions
	for (const auto& function : { REL::RelocationID(100857, 107647), REL::RelocationID(100874, 107670), REL::RelocationID(100876, 107672), REL::RelocationID(100877, 107673) }) {
		const auto* code = reinterpret_cast<const std::uint8_t*>(function.address());
		for (const auto* lea = code; lea < code + SCAN_BYTES; ++lea) {
			// REX.W/REX.WR 8D with a RIP-relative ModRM
			const bool isRipLea = (lea[0] & 0xFB) == 0x48 && lea[1] == 0x8D && (lea[2] & 0xC7) == 0x05;
			const auto site = reinterpret_cast<std::uintptr_t>(lea);
			if (isRipLea && site + LEA_SIZE + *reinterpret_cast<const std::int32_t*>(lea + LEA_DISP_OFFSET) == vanillaPool)
				leaSites.insert(site);
		}
	}
	if (leaSites.size() != POOL_REFERENCES) {
		logger::warn("[SKYLIGHTING] Found {}/{} alpha group pool references, keeping vanilla pool of {}", leaSites.size(), POOL_REFERENCES, VANILLA_POOL_SIZE);
		return;
	}

	// Allocated near the executable so the patched rel32 displacements can reach it
	constexpr std::size_t poolBytes = POOL_SIZE * sizeof(RE::BSBatchRenderer::GeometryGroup);
	static SKSE::Trampoline poolMemory{ "Skylighting alpha group pool" };
	poolMemory.create(poolBytes);
	void* poolData = poolMemory.allocate(poolBytes);
	std::memset(poolData, 0, poolBytes);  // Trampoline fills with int3, the engine expects a zeroed .bss pool
	const auto pool = reinterpret_cast<std::uintptr_t>(poolData);
	for (const auto site : leaSites) {
		const auto displacement = static_cast<std::intptr_t>(pool) - static_cast<std::intptr_t>(site + LEA_SIZE);
		assert(displacement >= INT32_MIN && displacement <= INT32_MAX);
		const auto displacement32 = static_cast<std::int32_t>(displacement);
		REL::safe_write(site + LEA_DISP_OFFSET, &displacement32, sizeof(displacement32));
	}
	poolCapacity = POOL_SIZE;
	logger::info("[SKYLIGHTING] Alpha group pool grown from {} to {}", VANILLA_POOL_SIZE, POOL_SIZE);
}

RE::BSBatchRenderer::GeometryGroup* Skylighting::BSShaderAccumulator_StartGroupingAlphas::thunk(RE::BSShaderAccumulator* accumulator, RE::NiBound* bound)
{
	// The engine allocates from this pool without a bounds check; callers already handle a null group
	static REL::Relocation<std::uint32_t*> poolCount{ REL::RelocationID(528319, 415271) };
	if (*poolCount >= poolCapacity) {
		static Util::OnceFlag warned;
		if (warned.First())
			logger::warn("[SKYLIGHTING] Alpha group pool full, extra ordered geometry renders unsorted");
		return nullptr;
	}
	return func(accumulator, bound);
}

RE::BSEventNotifyControl Skylighting::MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	// When entering a new cell through a loadscreen, update every frame until completion
	if (a_event->menuName == RE::LoadingMenu::MENU_NAME) {
		if (!a_event->opening)
			globals::features::skylighting.queuedResetSkylighting.store(true);
	}

	return RE::BSEventNotifyControl::kContinue;
}
#undef I18N_KEY_PREFIX
