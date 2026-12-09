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
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/FrameClock.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"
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

		precipitationOcclusion.texture->GetDesc(&texDesc);
		precipitationOcclusion.depthSRV->GetDesc(&srvDesc);
		precipitationOcclusion.views[0]->GetDesc(&dsvDesc);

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

	// In graph mode the render graph owns the volumes.
	if (!ORGSkylighting::Get().Setup(*this))
		CreateProbeVolumes();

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

void Skylighting::CreateProbeVolumes()
{
	if (texProbeArray)
		return;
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

	texProbeArray = new Texture3D(texDesc, ORGSkylighting::kProbeArrayId.data());
	texProbeArray->CreateSRV(srvDesc);
	texProbeArray->CreateUAV(uavDesc);

	texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R8_UINT;

	texAccumFramesArray = new Texture3D(texDesc, ORGSkylighting::kAccumFramesId.data());
	texAccumFramesArray->CreateSRV(srvDesc);
	texAccumFramesArray->CreateUAV(uavDesc);

	texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R32_UINT;

	texShadowBitmask = new Texture3D(texDesc, ORGSkylighting::kShadowBitmaskId.data());
	texShadowBitmask->CreateSRV(srvDesc);
	texShadowBitmask->CreateUAV(uavDesc);

	texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R8_UNORM;

	texShadowVisibility = new Texture3D(texDesc, ORGSkylighting::kShadowVisibilityId.data());
	texShadowVisibility->CreateSRV(srvDesc);
	texShadowVisibility->CreateUAV(uavDesc);

	// From the zenith capture.
	texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R8_UINT;

	texProbeCoverage = new Texture3D(texDesc, "Skylighting::ProbeCoverage");
	texProbeCoverage->CreateSRV(srvDesc);
	texProbeCoverage->CreateUAV(uavDesc);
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

	static float3 prevCellID = { 0, 0, 0 };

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
	float3 cellIDDiff = prevCellID - cellID;
	prevCellID = cellID;

	return {
		.OcclusionViewProj = OcclusionTransform,
		.ZenithViewProj = ZenithTransform,
		.OcclusionSHBasis4Pi = OcclusionSHBasis4Pi,
		.PosOffset = cellOrigin - eyePos,
		.ArrayOrigin = {
			((int)cellID.x - probeArrayDims[0] / 2) % probeArrayDims[0],
			((int)cellID.y - probeArrayDims[1] / 2) % probeArrayDims[1],
			((int)cellID.z - probeArrayDims[2] / 2) % probeArrayDims[2] },
		.ValidMargin = { (int)cellIDDiff.x, (int)cellIDDiff.y, (int)cellIDDiff.z },
		.ZenithOffset = eyePos - zenithEyePos,
		.ZenithValid = zenithValid,
		.MinDiffuseVisibility = settings.MinDiffuseVisibility,
		.MinSpecularVisibility = settings.MinSpecularVisibility,
		.AccumulateOcclusion = !zenithFrame
	};
}

void Skylighting::Prepass()
{
	if (globals::state->isMapMenuOpen)
		return;

	// Probes update under a full sky only, as the capture found it.
	if (!Snapshot::Core().fullSky)
		return;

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

	// Set PS shader resources
	{
		ID3D11ShaderResourceView* srv = ProbeArraySRV();
		context->PSSetShaderResources(50, 1, &srv);

		srv = ShadowVisibilitySRV();
		context->PSSetShaderResources(53, 1, &srv);

		std::array<ID3D11ShaderResourceView*, 2> coverageSrvs = { ProbeCoverageSRV(), ZenithSRV() };
		context->PSSetShaderResources(51, (uint)coverageSrvs.size(), coverageSrvs.data());
	}
}

void Skylighting::PostPostLoad()
{
	logger::info("[SKYLIGHTING] Hooking BSLightingShaderProperty::GetPrecipitationOcclusionMapRenderPassesImp");
	stl::write_vfunc<0x2D, BSLightingShaderProperty_GetPrecipitationOcclusionMapRenderPassesImpl>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_thunk_call<Main_Precipitation_RenderOcclusion>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x3A1, 0x3A1, 0x3BF));

	stl::write_thunk_call<SetViewFrustum>(REL::RelocationID(25643, 26185).address() + REL::Relocate(0x5D9, 0x59D));

	BSShaderAccumulator_StartGroupingAlphas::GrowPool();
	stl::write_vfunc<0x28, BSShaderAccumulator_StartGroupingAlphas>(RE::VTABLE_BSShaderAccumulator[0]);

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

		if (auto userData = a_geometry->GetUserData()) {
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

void Skylighting::RenderSkyOcclusionMap(RE::Precipitation* a_precip, bool a_dclf)
{
	[[maybe_unused]] auto state = globals::state;  // Tracy only

	// Native mode: nothing the engine draws reaches the GPU, so the engine has nothing to draw into the map: no slot of its depth table is
	// lent to it, the engine culls nothing for it, and nothing clears it here. Drawcall Limit Fix draws the map, and ORGSkylighting clears it
	// with its own pass's load operation after the probe update read it. CS places the map's camera and computes its projection from the
	// precipitation block (Snapshot::PrecipitationOcclusion), with no engine call.
	const bool native = RenderGraph::Engine::Native::Active();

	auto& dclf = globals::features::drawcallLimitFix;
	// Held by a Drawcall Limit Fix load hold: rendered here without the engine's cull, as DCLF's own variant is.
	const bool held = !a_dclf && dclf.OcclusionHeld(DrawcallLimitFix::kSkyOcclusion);
	// With the probe update on the graph, the zenith capture goes into texOcclusion, whoever draws it, and the graph copies it.
	// On D3D11 it needs the engine's own draw into its own map: Drawcall Limit Fix and native mode draw into texOcclusion only.
	auto& graph = ORGSkylighting::Get();
	const bool onGraph = graph.IsActive();
	const bool zenith = zenithDue && (onGraph ? graph.ZenithReady() : !a_dclf && !held && !native && texZenithOcclusion);
	zenithFrame = zenith;
	// The frame's sky direction (BeginOcclusionFrame), whichever point renders the map; straight down for the zenith capture.
	const float3 direction = zenith ? float3{ 0.0f, 0.0f, -1.0f } : occlusionDirection;
	const float cubeSize = zenith ? ZENITH_OCCLUSION_EXTENT : occlusionDistance;

	const auto keepProjection = [&](const REX::W32::XMFLOAT4X4& a_projection) {
		if (zenith) {
			ZenithTransform = a_projection;
			zenithEyePending = true;
		} else {
			// Every probe used to evaluate this same basis; evaluate it once per capture instead.
			const auto basis = SphericalHarmonics::Scale(SphericalHarmonics::Evaluate(-occlusionDirection), 4.0f * std::numbers::pi_v<float>);  // 4 pi from Monte Carlo
			OcclusionSHBasis4Pi = float4{ basis.c0, basis.c1[0], basis.c1[1], basis.c1[2] };
			OcclusionTransform = a_projection;
		}
	};

	if (native) {
		const auto* block = Snapshot::PrecipitationOcclusion::Current();
		const auto& snapshot = Snapshot::Current();
		const auto* main = snapshot ? &snapshot->cameras.Current(Snapshot::ViewId::Main) : nullptr;
		if (!block || !block->mask.valid || !main || !main->valid)
			return;
		// The engine's ComputeProjection ran twice for this map, so the camera's previous forward is the direction itself.
		const RE::NiPoint3 forward{ direction.x, direction.y, direction.z };
		// Placed at the frame camera's eye, which the probes' positions are relative to (Util::GetEyePosition), ahead along its forward:
		// the drawn camera, which late look and the presentation blend move off the snapshot's.
		const auto& drawn = Snapshot::FrameCamera::View();
		auto eye = Snapshot::PrecipitationOcclusion::EyeOf(drawn.valid ? drawn : *main);
		const auto& frameEye = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		eye.position = { frameEye.x, frameEye.y, frameEye.z };
		const Snapshot::PrecipitationOcclusion::ProjectionInputs inputs{ forward, cubeSize, forward, eye, block->fixed };
		{
			ZoneScopedN("Skylighting - Setup Projection");
			occlusionCamera = Snapshot::PrecipitationOcclusion::Compute(inputs, zenith ? nullptr : &QuarterFrustum);
			dclf.OcclusionView(DrawcallLimitFix::kSkyOcclusion);
		}
		(void)graph.TakeOcclusionCleared();
		if (a_dclf)
			graph.NoteOcclusionDrawn();
		const auto projection = Snapshot::PrecipitationOcclusion::Projection(occlusionCamera, inputs.eye.position);
		REX::W32::XMFLOAT4X4 transform;
		static_assert(sizeof(transform) == sizeof(projection));
		std::memcpy(&transform, projection.data(), sizeof(transform));
		keepProjection(transform);
		return;
	}

	auto* precipitation = &CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];
	const RE::BSGraphics::DepthStencilData precipitationCopy = *precipitation;
	auto* target = zenith && !onGraph ? texZenithOcclusion : texOcclusion;

	if (target == texZenithOcclusion) {
		// Bound to pixel shaders since the last Prepass; unbind before writing it as depth
		ID3D11ShaderResourceView* nullSrv = nullptr;
		globals::d3d::context->PSSetShaderResources(52, 1, &nullSrv);
	}
	precipitation->depthSRV = target->srv.get();
	precipitation->texture = target->resource.get();
	precipitation->views[0] = target->dsv.get();

	static float& PrecipitationShaderCubeSize = (*(float*)REL::RelocationID(515451, 401590).address());
	float originalPrecipitationShaderCubeSize = PrecipitationShaderCubeSize;

	static RE::NiPoint3& PrecipitationShaderDirection = (*(RE::NiPoint3*)REL::RelocationID(515509, 401648).address());
	RE::NiPoint3 originalParticleShaderDirection = PrecipitationShaderDirection;

	inOcclusion = true;
	PrecipitationShaderCubeSize = cubeSize;

	float originaLastCubeSize = a_precip->lastCubeSize;
	a_precip->lastCubeSize = PrecipitationShaderCubeSize;

	PrecipitationShaderDirection = { direction.x, direction.y, direction.z };

	static REL::Relocation<void(RE::Precipitation*, RE::NiPointer<RE::NiCamera>)> _computeProjection{ REL::RelocationID(25643, 26185) };
	// With Drawcall Limit Fix drawing it (a_dclf), its native variant of this map: DCLF draws every occluder from its own tables,
	// GPU-culled, in its shadow epoch, so the engine's cull and registration (SetupMask) are skipped and RenderMask only sets the camera
	// and clears the map. Otherwise, or on a frame DCLF did not draw it, the engine does.
	const bool engine = !a_dclf && !held;
	{
		ZoneScopedN("Skylighting - Setup Projection");
		// The engine positions the precipitation camera using its previous world
		// forward, then publishes the new rotation. At the early shadow hook that
		// forward can belong to a different pass. Prime it with this sample's
		// direction before snapping the map; otherwise the probe grid can lie
		// several map widths outside the rendered quarter.
		if (a_dclf)
			_computeProjection(a_precip, a_precip->occlusionData.camera);
		_computeProjection(a_precip, a_precip->occlusionData.camera);
		if (engine)
			a_precip->SetupMask();
		else if (auto* accumulator = a_precip->occlusionData.accumulator.get())
			accumulator->camera = a_precip->occlusionData.camera.get();  // what SetupMask sets
		dclf.OcclusionView(DrawcallLimitFix::kSkyOcclusion);
	}

	BSParticleShaderRainEmitter* rain = new BSParticleShaderRainEmitter;
	{
		CS_GPU_ZONE(state->tracyCtx, "Skylighting - Render Height Map");
		globals::profiler->BeginPass("Skylighting::OcclusionMask");
		a_precip->RenderMask((RE::BSParticleShaderRainEmitter*)rain);
		// RenderMask defers its clear until the first engine draw. The DCLF
		// accumulator may be empty, so explicitly discard the previous sky
		// direction's depths before the shadow epoch draws into this map.
		// On the ORG path the graph cleared the twin after the last probe
		// update read it (ORGSkylighting::Update), unless the engine drew
		// into the map since; then no D3D11 clear is needed.
		const bool clearedOnGraph = graph.TakeOcclusionCleared();
		if (a_dclf) {
			if (!clearedOnGraph)
				globals::d3d::context->ClearDepthStencilView(texOcclusion->dsv.get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
			graph.NoteOcclusionDrawn();
		}
		globals::profiler->EndPass();
	}
	inOcclusion = false;

	keepProjection(((RE::BSParticleShaderRainEmitter*)rain)->occlusionProjection);

	delete rain;

	PrecipitationShaderCubeSize = originalPrecipitationShaderCubeSize;
	a_precip->lastCubeSize = originaLastCubeSize;

	PrecipitationShaderDirection = originalParticleShaderDirection;

	// The slot is restored next, so a clear RenderMask left armed must not outlive the lent view.
	dclf.DropArmedOcclusionClear(target->dsv.get(), !a_dclf);
	*precipitation = precipitationCopy;

	{
		ZoneScopedN("Skylighting - Restore Projection");
		_computeProjection(a_precip, a_precip->occlusionData.camera);
	}
}

namespace
{
	/** @brief The frame's precipitation for the occlusion maps: native reads the capture's precipitation block, guest the sky. */
	struct OcclusionPrecipitation
	{
		const Snapshot::PrecipitationOcclusion::Block* block = nullptr;  // native only
		RE::Sky* sky = nullptr;                                          // guest only
		bool present = false;                                            // native: the block has precipitation; guest: there is a sky
	};

	OcclusionPrecipitation ReadOcclusionPrecipitation(bool a_native)
	{
		OcclusionPrecipitation result;
		if (a_native) {
			result.block = Snapshot::PrecipitationOcclusion::Current();
			result.present = result.block && result.block->precipitation;
		} else {
			result.sky = CS_ENGINE_READ(Sky, RecordTime, globals::game::sky);
			result.present = result.sky != nullptr;
		}
		return result;
	}
}

void Skylighting::RenderOcclusionAtShadowMaps()
{
	auto& dclf = globals::features::drawcallLimitFix;
	if (!loaded || !dclf.loaded || !globals::shaderCache->IsEnabled() || Util::IsInterior())
		return;
	const bool native = RenderGraph::Engine::Native::Active();
	const auto [block, sky, present] = ReadOcclusionPrecipitation(native);
	if (!present)
		return;
	ZoneScoped;

	BeginOcclusionFrame();
	auto* precip = sky ? sky->precip : nullptr;
	RE::NiPointer<RE::BSGeometry> precipObject;
	if (precip)
		precipObject = precip->currentPrecip ? precip->currentPrecip : precip->lastPrecip;
	const bool hasObject = native ? block->object : precipObject != nullptr;
	// The maps DCLF draws in this frame's shadow epoch; the others the engine renders at its occlusion point (RenderOcclusion).
	const bool precipitationMask = hasObject && dclf.OcclusionReady(DrawcallLimitFix::kPrecipitationOcclusion);
	const bool skyMap = dclf.OcclusionReady(DrawcallLimitFix::kSkyOcclusion);
	if (!precipitationMask && !skyMap)
		return;

	auto state = globals::state;
	CS_GPU_ZONE(state->tracyCtx, "Occlusion Maps (Drawcall Limit Fix)");
	state->BeginPerfEvent("Occlusion Maps (Drawcall Limit Fix)");
	// Native makes no engine call and leaves the renderer's state alone: the capture placed the mask's camera, so only DCLF's view is left.
	if (native) {
		if (precipitationMask)
			dclf.OcclusionView(DrawcallLimitFix::kPrecipitationOcclusion);
		if (skyMap)
			RenderSkyOcclusionMap(nullptr, true);
		state->EndPerfEvent();
		return;
	}
	// Before the engine's shadow maps, so whatever RenderMask leaves of the renderer's state (its targets, viewport, camera) the shadow maps
	// set again as they did; the camera the shadow maps begin with is put back besides (EarlyPrepasses reads its eye after them). As
	// Upscaling's hook of the engine's occlusion point: the maps' viewport is not scaled by dynamic resolution.
	auto& shadowState = CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState)->GetRuntimeData();
	const auto posAdjust = shadowState.posAdjust;
	const auto previousPosAdjust = shadowState.previousPosAdjust;
	const auto cameraData = shadowState.cameraData;
	auto& graphicsState = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState)->GetRuntimeData();
	const auto dynamicResolutionLock = graphicsState.dynamicResolutionLock;
	graphicsState.dynamicResolutionLock = 1;
	if (precipitationMask)
		dclf.RenderPrecipitationMask(precip, precipObject.get(), true);
	if (skyMap)
		RenderSkyOcclusionMap(precip, true);
	graphicsState.dynamicResolutionLock = dynamicResolutionLock;
	shadowState.posAdjust = posAdjust;
	shadowState.previousPosAdjust = previousPosAdjust;
	shadowState.cameraData = cameraData;
	state->EndPerfEvent();
}

void Skylighting::RenderOcclusion()
{
	ZoneScopedS(8);
	auto shaderCache = globals::shaderCache;
	auto state = globals::state;
	const bool native = RenderGraph::Engine::Native::Active();

	// Native makes no engine render call here: the maps DCLF did not draw this frame are drawn without the engine's cull (no occluders),
	// as a held map is.
	if (!shaderCache->IsEnabled() && !native) {
		CS_GPU_ZONE(globals::state->tracyCtx, "Precipitation Mask");
		state->BeginPerfEvent("Precipitation Mask");
		Main_Precipitation_RenderOcclusion::func();
		state->EndPerfEvent();
		return;
	}

	const auto [block, sky, present] = ReadOcclusionPrecipitation(native);
	if (!present || Util::IsInterior())
		return;

	// The maps Drawcall Limit Fix drew in its shadow epoch (RenderOcclusionAtShadowMaps) are done: the engine renders the others
	// whole here (OcclusionNeedsEngine), every map without it.
	auto& dclf = globals::features::drawcallLimitFix;
	BeginOcclusionFrame();

	auto* precip = sky ? sky->precip : nullptr;

	{
		CS_GPU_ZONE(globals::state->tracyCtx, "Precipitation Mask");
		state->BeginPerfEvent("Precipitation Mask");

		if (native) {
			// The capture placed the mask's camera, so only DCLF's view is left.
			if (block->object && dclf.OcclusionNeedsEngine(DrawcallLimitFix::kPrecipitationOcclusion))
				dclf.OcclusionView(DrawcallLimitFix::kPrecipitationOcclusion);
		} else {
			auto precipObject = precip->currentPrecip;
			if (!precipObject) {
				precipObject = precip->lastPrecip;
			}
			if (precipObject && dclf.OcclusionNeedsEngine(DrawcallLimitFix::kPrecipitationOcclusion))
				dclf.RenderPrecipitationMask(precip, precipObject.get(), false);
		}

		state->EndPerfEvent();
	}

	{
		CS_GPU_ZONE(globals::state->tracyCtx, "Skylighting Mask");
		state->BeginPerfEvent("Skylighting Mask");

		if (dclf.OcclusionNeedsEngine(DrawcallLimitFix::kSkyOcclusion))
			RenderSkyOcclusionMap(precip, false);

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
