#include "Skylighting.h"

#include "Deferred.h"
#include "I18n/I18n.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"
#include "Utils/SphericalHarmonics.h"
#include "Utils/VersionedRelocation.h"

#include <numbers>

#define I18N_KEY_PREFIX "feature.skylighting."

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
		probeArray = create("Skylighting::ProbeArray");

		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R8_UINT;
		accumFramesArray = create("Skylighting::AccumFramesArray");
		probeCoverage = create("Skylighting::ProbeCoverage");

		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R32_UINT;
		shadowBitmask = create("Skylighting::ShadowBitmask");

		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R8_UNORM;
		shadowVisibility = create("Skylighting::ShadowVisibility");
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
	queuedResetSkylighting = true;
	return true;
}

void Skylighting::ReleaseProbeVolumes()
{
	if (!texProbeArray)
		return;
	ID3D11ShaderResourceView* nullViews[4] = {};
	auto context = globals::d3d::context;
	context->PSSetShaderResources(50, 2, nullViews);
	context->PSSetShaderResources(53, 1, nullViews);
	context->VSSetShaderResources(50, 4, nullViews);
	for (auto** volume : { &texProbeArray, &texAccumFramesArray, &texProbeCoverage, &texShadowBitmask, &texShadowVisibility }) {
		delete *volume;
		*volume = nullptr;
	}
	queuedResetSkylighting = true;
}

void Skylighting::ResetSkylighting()
{
	// Without volumes there is nothing to clear; queuedResetSkylighting stays set, so the reset runs once they exist.
	if (!EnsureProbeVolumes())
		return;
	auto context = globals::d3d::context;
	// Unit SH (fully unoccluded), matching Skylighting::UNIT_SH; probes the occlusion map does not reach would otherwise keep the previous location's values
	const float unitSH[4] = { std::sqrt(4.0f * std::numbers::pi_v<float>), 0.0f, 0.0f, 0.0f };
	context->ClearUnorderedAccessViewFloat(texProbeArray->uav.get(), unitSH);

	// ClearUnorderedAccessViewUint always reads four values
	const UINT clr[4] = { 0, 0, 0, 0 };
	context->ClearUnorderedAccessViewUint(texAccumFramesArray->uav.get(), clr);
	const UINT unknownCoverage[4] = { COVERAGE_UNKNOWN, COVERAGE_UNKNOWN, COVERAGE_UNKNOWN, COVERAGE_UNKNOWN };
	context->ClearUnorderedAccessViewUint(texProbeCoverage->uav.get(), unknownCoverage);
	zenithValid = false;
	zenithEyePending = false;
	// All 32 history bits lit, so a reset does not fade in from black while the history refills
	const UINT litHistory[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
	context->ClearUnorderedAccessViewUint(texShadowBitmask->uav.get(), litHistory);

	float clrf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	context->ClearUnorderedAccessViewFloat(texShadowVisibility->uav.get(), clrf);

	// Grid bottom is stale until the next in-world buffer update, so don't cull this frame
	probeGridBottomZ = -FLT_MAX;
	queuedResetSkylighting = false;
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
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	{
		auto& precipitationOcclusion = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};

		REX::W32::AsReal(precipitationOcclusion.texture)->GetDesc(&texDesc);
		REX::W32::AsReal(precipitationOcclusion.depthSRV)->GetDesc(&srvDesc);
		REX::W32::AsReal(precipitationOcclusion.views[0])->GetDesc(&dsvDesc);

		delete texOcclusion;
		texOcclusion = new Texture2D(texDesc, "Skylighting::Occlusion");
		texOcclusion->CreateSRV(srvDesc);
		texOcclusion->CreateDSV(dsvDesc);

		delete texZenithOcclusion;
		texZenithOcclusion = new Texture2D(texDesc, "Skylighting::ZenithOcclusion");
		texZenithOcclusion->CreateSRV(srvDesc);
		texZenithOcclusion->CreateDSV(dsvDesc);
	}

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

		D3D11_SAMPLER_DESC wrapDesc = {};
		wrapDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		wrapDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		wrapDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		wrapDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		wrapDesc.MaxAnisotropy = 1;
		wrapDesc.MinLOD = 0;
		wrapDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&wrapDesc, linearWrapSampler.put()));
		Util::SetResourceName(linearWrapSampler.get(), "Skylighting::LinearWrapSampler");
	}

	CompileComputeShaders();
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

float3 Skylighting::GetProbeCellSize() const
{
	return {
		occlusionDistance / probeArrayDims[0],
		occlusionDistance / probeArrayDims[1],
		occlusionDistance * .5f / probeArrayDims[2]
	};
}

float3 Skylighting::GetProbeCellID(const float3& a_eyePos) const
{
	const auto cellID = a_eyePos / GetProbeCellSize();
	return { round(cellID.x), round(cellID.y), round(cellID.z) };
}

Skylighting::SkylightingCB Skylighting::BuildBufferData(const float3& a_eyePos) const
{
	const auto cellID = GetProbeCellID(a_eyePos);

	return {
		.OcclusionViewProj = OcclusionTransform,
		.ZenithViewProj = ZenithTransform,
		.OcclusionSHBasis4Pi = OcclusionSHBasis4Pi,
		.PosOffset = cellID * GetProbeCellSize() - a_eyePos,
		.ArrayOrigin = {
			((int)cellID.x - probeArrayDims[0] / 2) % probeArrayDims[0],
			((int)cellID.y - probeArrayDims[1] / 2) % probeArrayDims[1],
			((int)cellID.z - probeArrayDims[2] / 2) % probeArrayDims[2] },
		// A pending capture was taken from this frame's eye
		.ZenithOffset = zenithEyePending ? float3{} : a_eyePos - zenithEyePos,
		// False once Skylighting is switched off live: its capture is no longer bound for the shaders that read it
		.ZenithValid = loaded && (zenithValid || zenithEyePending),
		.MinDiffuseVisibility = settings.MinDiffuseVisibility,
		.MinSpecularVisibility = settings.MinSpecularVisibility,
		.AccumulateOcclusion = !zenithFrame
	};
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

	const auto cellID = GetProbeCellID(eyePos);
	probeGridBottomZ = (cellID.z - probeArrayDims[2] * .5f) * GetProbeCellSize().z;
	const float3 cellIDDiff = prevCellID - cellID;
	prevCellID = cellID;

	auto data = BuildBufferData(eyePos);
	data.ValidMargin[0] = (int)cellIDDiff.x;
	data.ValidMargin[1] = (int)cellIDDiff.y;
	data.ValidMargin[2] = (int)cellIDDiff.z;
	return data;
}

void Skylighting::Prepass()
{
	if (globals::state->isMapMenuOpen)
		return;

	// Shaders return unit SH inside interior cells (SharedData::InInterior), so the probe volumes are freed after a
	// short stay indoors and recreated, cleared and rebuilt on the first exterior frame.
	const bool interiorCell = Util::IsInterior();
	interiorFrames = interiorCell ? interiorFrames + 1 : 0;
	if (interiorFrames > kReleaseInteriorFrames)
		ReleaseProbeVolumes();
	else if (!interiorCell)
		EnsureProbeVolumes();

	bool interior = true;

	if (auto sky = globals::game::sky)
		interior = sky->mode.get() != RE::Sky::Mode::kFull;

	if (interior || !texProbeArray) {
		// Volumes recreated this frame are not bound yet: bind them even when the probes are not updated.
		if (texProbeArray)
			BindProbeVolumes();
		return;
	}

	TracyD3D11Zone(globals::state->tracyCtx, "Skylighting - Update Probes");

	auto context = globals::d3d::context;

	{
		auto renderer = globals::game::renderer;
		auto& esramDepthStencil = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM];

		std::array<ID3D11ShaderResourceView*, 5> srvs = {
			texOcclusion->srv.get(),
			shadowCascadeSRV ? shadowCascadeSRV : nullptr,
			shadowCascadeSRV ? globals::deferred->directionalShadowLights->srv.get() : nullptr,
			shadowCascadeSRV ? REX::W32::AsReal(esramDepthStencil.depthSRV) : nullptr,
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

	BindProbeVolumes();
}

void Skylighting::BindProbeVolumes()
{
	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* srv = texProbeArray->srv.get();
	context->PSSetShaderResources(50, 1, &srv);

	srv = texShadowVisibility->srv.get();
	context->PSSetShaderResources(53, 1, &srv);

	std::array<ID3D11ShaderResourceView*, 2> coverageSrvs = { texProbeCoverage->srv.get(), texZenithOcclusion->srv.get() };
	context->PSSetShaderResources(51, (uint)coverageSrvs.size(), coverageSrvs.data());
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

RE::BSShaderProperty::RenderPassArray* Skylighting::BSLightingShaderProperty_GetPrecipitationOcclusionMapRenderPassesImpl::thunk(
	RE::BSLightingShaderProperty* property,
	RE::BSGeometry* geometry,
	[[maybe_unused]] uint32_t renderMode,
	[[maybe_unused]] RE::BSGraphics::BSShaderAccumulator* accumulator)
{
	auto& skylighting = globals::features::skylighting;

	auto batch = accumulator->GetRuntimeData().batchRenderer;
	batch->geometryGroups[14]->flags &= ~1;

	using enum RE::BSShaderProperty::EShaderPropertyFlag;
	using enum RE::BSUtilityShader::Flags;

	auto* precipitationOcclusionMapRenderPassList = &property->occlusionPasses;

	precipitationOcclusionMapRenderPassList->Clear();
	if (skylighting.inOcclusion) {
		if (property->flags.any(kSkinned) && property->flags.none(kTreeAnim))
			return precipitationOcclusionMapRenderPassList;
	} else {
		if (property->flags.any(kSkinned))
			return precipitationOcclusionMapRenderPassList;
	}

	constexpr float minOccluderRadius = 32.0f;
	const bool validOccluder = property->flags.any(kZBufferWrite) &&
	                           property->flags.none(kRefraction, kTempRefraction, kLODLandscape, kEyeReflect, kDecal, kDynamicDecal) &&
	                           (skylighting.inOcclusion || property->flags.none(kMultiTextureLandscape, kNoLODLandBlend));
	if (!validOccluder || !(geometry->worldBound.radius > minOccluderRadius))
		return precipitationOcclusionMapRenderPassList;

	if (skylighting.inOcclusion) {
		// Only occluders above a probe lie on its ray to the sky
		if (geometry->worldBound.center.z + geometry->worldBound.radius < skylighting.probeGridBottomZ - OCCLUSION_BELOW_GRID_MARGIN)
			return precipitationOcclusionMapRenderPassList;

		if (auto userData = geometry->GetUserData()) {
			RE::BSFadeNode* fadeNode = nullptr;

			RE::NiNode* parent = geometry->parent;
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
						return precipitationOcclusionMapRenderPassList;
					}
				}
			}
		}
	}

	stl::enumeration<RE::BSUtilityShader::Flags> technique;
	technique.set(RenderDepth);

	if (property->flags.any(kVertexColors)) {
		technique.set(Vc);
	}

	const auto alphaProperty = static_cast<RE::NiAlphaProperty*>(geometry->GetGeometryRuntimeData().alphaProperty.get());
	if (alphaProperty && alphaProperty->GetAlphaTesting()) {
		technique.set(Texture);
		technique.set(AlphaTest);
	}

	if (property->flags.any(kLODObjects, kHDLODObjects)) {
		technique.set(LodObject);
	}

	if (property->flags.any(kTreeAnim)) {
		technique.set(TreeAnim);
	}

	precipitationOcclusionMapRenderPassList->EmplacePass(
		globals::game::utilityShader,
		property,
		geometry,
		technique.underlying() + static_cast<uint32_t>(ShaderTechnique::UtilityGeneralStart));
	return precipitationOcclusionMapRenderPassList;
}

void Skylighting::SetViewFrustum::thunk(RE::NiCamera* a_camera, RE::NiFrustum* a_frustum)
{
	auto& skylighting = globals::features::skylighting;

	if (skylighting.inOcclusion && !skylighting.zenithFrame) {
		uint corner = skylighting.frameCount % 4;

		float frustumSize = a_frustum->fTop;

		a_frustum->fBottom = (corner == 0 || corner == 1) ? -frustumSize : 0.0f;
		a_frustum->fLeft = (corner == 0 || corner == 2) ? -frustumSize : 0.0f;
		a_frustum->fRight = (corner == 1 || corner == 3) ? frustumSize : 0.0f;
		a_frustum->fTop = (corner == 2 || corner == 3) ? frustumSize : 0.0f;
	}

	func(a_camera, a_frustum);
}

void Skylighting::RenderOcclusion()
{
	ZoneScopedS(8);
	auto shaderCache = globals::shaderCache;
	auto state = globals::state;
	auto renderer = globals::game::renderer;
	auto sky = globals::game::sky;

	if (!shaderCache->IsEnabled()) {
		TracyD3D11Zone(globals::state->tracyCtx, "Precipitation Mask");
		state->BeginPerfEvent("Precipitation Mask");
		Main_Precipitation_RenderOcclusion::func();
		state->EndPerfEvent();
		return;
	}

	if (sky) {
		if (!Util::IsInterior()) {
			static bool doPrecip = false;

			auto precip = sky->precip;

			{
				TracyD3D11Zone(globals::state->tracyCtx, "Precipitation Mask");
				state->BeginPerfEvent("Precipitation Mask");

				doPrecip = false;

				auto precipObject = precip->currentPrecip;
				if (!precipObject) {
					precipObject = precip->lastPrecip;
				}
				if (precipObject) {
					precip->SetupMask();
					auto& effect = precipObject->GetGeometryRuntimeData().shaderProperty;
					auto shaderProp = effect.get();
					auto particleShaderProperty = netimmerse_cast<RE::BSParticleShaderProperty*>(shaderProp);
					auto rain = (RE::BSParticleShaderRainEmitter*)(particleShaderProperty->particleEmitter);

					globals::profiler->BeginPass("Skylighting::PrecipMask");
					precip->RenderMask(rain);
					globals::profiler->EndPass();
				}

				state->EndPerfEvent();
			}

			{
				TracyD3D11Zone(globals::state->tracyCtx, "Skylighting Mask");
				state->BeginPerfEvent("Skylighting Mask");

				if (queuedResetSkylighting)
					ResetSkylighting();

				frameCount++;
				zenithFrame = frameCount % ZENITH_INTERVAL == 0;

				auto& precipitation = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];
				RE::BSGraphics::DepthStencilData precipitationCopy = precipitation;

				auto* target = zenithFrame ? texZenithOcclusion : texOcclusion;
				if (zenithFrame) {
					// Bound to pixel shaders since the last Prepass; unbind before writing it as depth
					ID3D11ShaderResourceView* nullSrv = nullptr;
					globals::d3d::context->PSSetShaderResources(52, 1, &nullSrv);
				}
				precipitation.depthSRV = REX::W32::AsW32(target->srv.get());
				precipitation.texture = REX::W32::AsW32(target->resource.get());
				precipitation.views[0] = REX::W32::AsW32(target->dsv.get());

				static float& PrecipitationShaderCubeSize = (*(float*)REL::RelocationID(515451, 401590).address());
				float originalPrecipitationShaderCubeSize = PrecipitationShaderCubeSize;

				static RE::NiPoint3& PrecipitationShaderDirection = (*(RE::NiPoint3*)REL::RelocationID(515509, 401648).address());
				RE::NiPoint3 originalParticleShaderDirection = PrecipitationShaderDirection;

				inOcclusion = true;
				PrecipitationShaderCubeSize = zenithFrame ? ZENITH_OCCLUSION_EXTENT : occlusionDistance;

				float originaLastCubeSize = precip->lastCubeSize;
				precip->lastCubeSize = PrecipitationShaderCubeSize;

				float3 PrecipitationShaderDirectionF = { 0.0f, 0.0f, -1.0f };
				if (!zenithFrame) {
					constexpr float rcpRandMax = 1.f / RAND_MAX;
					static int randSeed = std::rand();
					static uint randFrameCount = 0;

					// r2 sequence
					float2 vPoint = float2(randSeed * rcpRandMax) + (float)randFrameCount * float2(0.245122333753f, 0.430159709002f);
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

					vPoint = { vPoint.x * cos(vPoint.y), vPoint.x * sin(vPoint.y) };

					PrecipitationShaderDirectionF = -float3{ vPoint.x, vPoint.y, sqrt(1 - vPoint.LengthSquared()) };
					PrecipitationShaderDirectionF.Normalize();
				}

				PrecipitationShaderDirection = { PrecipitationShaderDirectionF.x, PrecipitationShaderDirectionF.y, PrecipitationShaderDirectionF.z };

				static REL::Relocation<void(RE::Precipitation*, RE::NiPointer<RE::NiCamera>)> _computeProjection{ REL::RelocationID(25643, 26185) };
				{
					ZoneScopedN("Skylighting - Setup Projection");
					_computeProjection(precip, precip->occlusionData.camera);
					precip->SetupMask();
				}

				BSParticleShaderRainEmitter* rain = new BSParticleShaderRainEmitter;
				{
					TracyD3D11Zone(state->tracyCtx, "Skylighting - Render Height Map");
					globals::profiler->BeginPass("Skylighting::OcclusionMask");
					precip->RenderMask((RE::BSParticleShaderRainEmitter*)rain);
					globals::profiler->EndPass();
				}
				inOcclusion = false;

				const auto& projection = ((RE::BSParticleShaderRainEmitter*)rain)->occlusionProjection;
				if (zenithFrame) {
					ZenithTransform = projection;
					zenithEyePending = true;
				} else {
					// Every probe used to evaluate this same basis; evaluate it once per capture instead.
					const auto basis = SphericalHarmonics::Scale(SphericalHarmonics::Evaluate(-PrecipitationShaderDirectionF), 4.0f * std::numbers::pi_v<float>);  // 4 pi from Monte Carlo
					OcclusionSHBasis4Pi = float4{ basis.c0, basis.c1[0], basis.c1[1], basis.c1[2] };
					OcclusionTransform = projection;
				}

				delete rain;

				PrecipitationShaderCubeSize = originalPrecipitationShaderCubeSize;
				precip->lastCubeSize = originaLastCubeSize;

				PrecipitationShaderDirection = originalParticleShaderDirection;

				precipitation = precipitationCopy;

				{
					ZoneScopedN("Skylighting - Restore Projection");
					_computeProjection(precip, precip->occlusionData.camera);
				}

				state->EndPerfEvent();
			}
		}
	}
}

void Skylighting::CaptureShadowCascadeSRV()
{
	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* srv = nullptr;
	context->PSGetShaderResources(4, 1, &srv);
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
			globals::features::skylighting.queuedResetSkylighting = true;
	}

	return RE::BSEventNotifyControl::kContinue;
}
#undef I18N_KEY_PREFIX
