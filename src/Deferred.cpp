#include "Deferred.h"
#include "Features/ViewAtmosphere.h"
#include "GpuFrameTimer.h"
#include "Snapshot/EngineReads.h"

#include <DDSTextureLoader.h>

#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"
#include "VanillaBinding.h"

#include "Features/CSEditor.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExtendedMaterials.h"
#include "Features/IBL.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/Skylighting.h"
#include "Features/SubsurfaceScattering.h"
#include "Features/TerrainBlending.h"
#include "Features/Upscaling.h"

#include "Hooks.h"
#include "ORGDeferredClears.h"
#include "ORGDeferredComposite.h"
#include "EnginePorts/Engine.h"
#include "Features/DrawcallLimitFix/Native/RenderDepth.h"
#include "Features/DrawcallLimitFix/Native/RenderWorld.h"
#include "RenderGraph/Native/WorldPass.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Transients.h"
#include "RenderGraph/FrameAnchors.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"

namespace
{
	/** The sun's cascaded shadow map depth array, which the engine renders before any shadow mask pass. */
	ID3D11ShaderResourceView* GetSunCascadeDepth()
	{
		return REX::W32::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM].depthSRV);
	}
}

struct DepthStates
{
	ID3D11DepthStencilState* a[6][40];
};

struct BlendStates
{
	ID3D11BlendState* a[7][2][13][2];

	static BlendStates* GetSingleton()
	{
		static auto blendStates = reinterpret_cast<BlendStates*>(REL::RelocationID(524749, 411364).address());
		return blendStates;
	}
};

namespace
{
	/** @brief An engine render target Deferred remakes for itself, at kMAIN's size, with an RTV and an SRV. */
	struct DeferredTarget
	{
		RE::RENDER_TARGET target;
		const char* name;
		DXGI_FORMAT format;
	};

	constexpr UINT kDeferredTargetBinds = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

	// One table for SetupResources and for the engine targets' plans, so both make the same shapes.
	constexpr DeferredTarget kDeferredTargets[] = {
		{ ALBEDO, "Deferred::Albedo", DXGI_FORMAT_R10G10B10A2_UNORM },
		{ SPECULAR, "Deferred::Specular", DXGI_FORMAT_R11G11B10_FLOAT },
		{ REFLECTANCE, "Deferred::Reflectance", DXGI_FORMAT_R11G11B10_FLOAT },
		{ NORMALROUGHNESS, "Deferred::NormalRoughness", DXGI_FORMAT_R10G10B10A2_UNORM },
		{ MASKS, "Deferred::Masks", DXGI_FORMAT_R11G11B10_FLOAT },
		// Masks2 holds vertexAO; fp16 to allow blending.
		{ MASKS2, "Deferred::Masks2", DXGI_FORMAT_R16_UNORM },
		// TAA water history buffers need RGBA16: alpha stores premultiplied coverage for ISWaterBlend.
		{ RE::RENDER_TARGETS::kWATER_1, "Deferred::Water1", DXGI_FORMAT_R16G16B16A16_FLOAT },
		{ RE::RENDER_TARGETS::kWATER_2, "Deferred::Water2", DXGI_FORMAT_R16G16B16A16_FLOAT },
	};
}

void SetupRenderTarget(RE::RENDER_TARGET target, const char* name, D3D11_TEXTURE2D_DESC texDesc, D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc, D3D11_RENDER_TARGET_VIEW_DESC rtvDesc, D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc, DXGI_FORMAT format, uint bindFlags)
{
	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	auto device = globals::d3d::device;

	texDesc.BindFlags = bindFlags;
	texDesc.Format = format;
	srvDesc.Format = format;
	rtvDesc.Format = format;
	uavDesc.Format = format;

	// Graph modes: the engine target set declares the target with this shape from the start (PlanTargets).
	if (RenderGraph::Engine::GraphMode())
		return;

	auto& data = renderer->GetRuntimeData().renderTargets[target];

	if (data.UAV) {
		data.UAV->Release();
		data.UAV = nullptr;
	}
	if (data.RTV) {
		data.RTV->Release();
		data.RTV = nullptr;
	}
	if (data.SRVCopy) {
		data.SRVCopy->Release();
		data.SRVCopy = nullptr;
	}
	if (data.SRV) {
		data.SRV->Release();
		data.SRV = nullptr;
	}
	if (data.textureCopy) {
		data.textureCopy->Release();
		data.textureCopy = nullptr;
	}
	if (data.texture) {
		data.texture->Release();
		data.texture = nullptr;
	}

	DX::ThrowIfFailed(device->CreateTexture2D(&texDesc, nullptr, REX::W32::AsReal(&data.texture)));
	Util::SetResourceName(REX::W32::AsReal(data.texture), "%s", name);

	if (texDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE)
		DX::ThrowIfFailed(device->CreateShaderResourceView(REX::W32::AsReal(data.texture), &srvDesc, REX::W32::AsReal(&data.SRV)));

	if (texDesc.BindFlags & D3D11_BIND_RENDER_TARGET)
		DX::ThrowIfFailed(device->CreateRenderTargetView(REX::W32::AsReal(data.texture), &rtvDesc, REX::W32::AsReal(&data.RTV)));

	if (texDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(REX::W32::AsReal(data.texture), &uavDesc, REX::W32::AsReal(&data.UAV)));

	Util::SetResourceName(REX::W32::AsReal(data.texture), "%s", name);
	Util::SetResourceName(REX::W32::AsReal(data.SRV), "%s SRV", name);
	Util::SetResourceName(REX::W32::AsReal(data.RTV), "%s RTV", name);
	Util::SetResourceName(REX::W32::AsReal(data.UAV), "%s UAV", name);
}

void Deferred::SetupResources()
{
	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);

	{
		auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};

		REX::W32::AsReal(main.texture)->GetDesc(&texDesc);
		REX::W32::AsReal(main.SRV)->GetDesc(&srvDesc);
		REX::W32::AsReal(main.RTV)->GetDesc(&rtvDesc);
		REX::W32::AsReal(main.UAV)->GetDesc(&uavDesc);

		// Available targets:
		// MAIN ONLY ALPHA
		// WATER REFLECTIONS
		// BLURFULL_BUFFER
		// LENSFLAREVIS
		// SAO DOWNSCALED
		// SAO CAMERAZ+MIP_LEVEL_0_ESRAM
		// SAO_RAWAO_DOWNSCALED
		// SAO_RAWAO_PREVIOUS_DOWNSCALDE
		// SAO_TEMP_BLUR_DOWNSCALED
		// INDIRECT
		// INDIRECT_DOWNSCALED
		// RAWINDIRECT
		// RAWINDIRECT_DOWNSCALED
		// RAWINDIRECT_PREVIOUS
		// RAWINDIRECT_PREVIOUS_DOWNSCALED
		// RAWINDIRECT_SWAP
		// VOLUMETRIC_LIGHTING_HALF_RES
		// VOLUMETRIC_LIGHTING_BLUR_HALF_RES
		// VOLUMETRIC_LIGHTING_QUARTER_RES
		// VOLUMETRIC_LIGHTING_BLUR_QUARTER_RES
		// TEMPORAL_AA_WATER_1
		// TEMPORAL_AA_WATER_2

		// The GBuffer and the water targets. With CS_ORG_ENGINE_TARGETS, ORG made them in these shapes already (PlanTargets).
		for (const auto& target : kDeferredTargets)
			SetupRenderTarget(target.target, target.name, texDesc, srvDesc, rtvDesc, uavDesc, target.format, kDeferredTargetBinds);
	}

	{
		auto device = globals::d3d::device;

		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &linearSampler));
		Util::SetResourceName(linearSampler, "Deferred::LinearSampler");

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &pointSampler));
		Util::SetResourceName(pointSampler, "Deferred::PointSampler");
	}

	// Directional shadow structured buffer (t98): CPU-written each frame, read-only on GPU.
	// One element holds the sun cascade data uploaded from BSShadowDirectionalLight.
	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(DirectionalShadowLightData);
		sbDesc.ByteWidth = sizeof(DirectionalShadowLightData);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = 1;

		delete directionalShadowLights;
		directionalShadowLights = new Buffer(sbDesc, nullptr, "Deferred::DirectionalShadowLights");
		directionalShadowLights->CreateSRV(srvDesc);
		// DCLF copies t98 from its CPU mirror. Watched before the first write, so the first frame's record is in the mirror too.
		DrawcallLimitFix::MirrorFrameBuffer(directionalShadowLights->resource.get());
	}

	// The composite on the render graph, in graph mode.
	ORGDeferredComposite::Get().Setup();
	// The GBuffer clears at the Prepass anchor, once the targets exist.
	ORGDeferredClears::Get().Setup();
}

void Deferred::PlanTargets()
{
	for (const auto& target : kDeferredTargets)
		RenderGraph::Engine::Targets::PlanTarget(target.target, { .owner = target.name, .format = target.format, .bindFlags = kDeferredTargetBinds, .mainSize = true, .dropCopy = true });
}

void Deferred::ReflectionsPrepasses()
{
	ZoneScoped;

	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	auto state = globals::state;

	state->activeReflections = true;
	globals::features::viewAtmosphere.Unbind();
	state->UpdateSharedData(false);

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	CS_ENGINE_READ(Shaders, RecordTime, globals::game::stateUpdateFlags)->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	Feature::ForEachLoadedFeature("ReflectionsPrepass", [](Feature* feature) { feature->ReflectionsPrepass(); }, true);
	FrameAnchors::Run(FrameAnchors::Anchor::ReflectionsPrepass);
	{
		ZoneScopedN("CS.ViewAtmosphere.RenderReflection");
		globals::features::viewAtmosphere.RenderReflection();
	}
}

void Deferred::EarlyPrepasses()
{
	ZoneScoped;
	const GpuFrameTimer::Section gpuSection("Early prepass");
	CS_GPU_ZONE(globals::state->tracyCtx, "Early Prepass");

	// Main::RenderShadowMaps returned: a main depth copy from here on is RenderDepth's, not the reflection cubemap's.
	RenderGraph::Engine::Skeleton::ShadowMapsReturned();

	sceneDepthFinal = false;

	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	globals::state->UpdateSharedData(false);

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	CS_ENGINE_READ(Shaders, RecordTime, globals::game::stateUpdateFlags)->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	// Shadow maps have just been rendered — upload BSShadowDirectionalLight data to t98.
	CopyShadowLightData();

	Feature::ForEachLoadedFeature("EarlyPrepass", [](Feature* feature) { feature->EarlyPrepass(); }, true);
	FrameAnchors::Run(FrameAnchors::Anchor::EarlyPrepass);
}

void Deferred::PrepassPasses()
{
	ZoneScoped;
	const GpuFrameTimer::Section gpuSection("World: prepass");
	CS_GPU_ZONE(globals::state->tracyCtx, "Prepass");

	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	{
		ZoneScopedN("CS.ViewAtmosphere.Prepare");
		globals::features::viewAtmosphere.Prepare();
	}
	Feature::ForEachLoadedFeature("Prepass", [](Feature* feature) { feature->Prepass(); }, true);
	Feature::ForEachLoadedFeature("PostPrepass", [](Feature* feature) { feature->PostPrepass(); }, true);
	// After PostPrepass: Screen Space Shadows hands its graph passes to this anchor there.
	FrameAnchors::Run(FrameAnchors::Anchor::Prepass);
	{
		ZoneScopedN("CS.ViewAtmosphere.Render");
		globals::features::viewAtmosphere.Render();
	}
}

void Deferred::StartDeferred()
{
	sceneDepthFinal = false;
	if (!globals::state->inWorld)
		return;
	globals::state->UpdateSharedData(true);

	// Native's RenderWorld draws from CS's frame: its forward targets are fixed, and no engine state flush follows to bind the G-buffer
	// or the per-frame buffer, so the shadow state and the bound constant buffers are left alone.
	if (RenderGraph::Engine::Native::WorldPass::InRenderWorld()) {
		const auto forward = RenderGraph::Engine::Native::WorldPass::ForwardTargets();
		for (uint i = 0; i < 4; i++)
			forwardRenderTargets[i] = forward[i];
		deferredPass = true;
		PrepassPasses();
		OverrideBlendStates();
		return;
	}

	auto shadowState = CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState);
	auto& renderTargets = shadowState->GetRuntimeData().renderTargets;
	auto& setRenderTargetMode = shadowState->GetRuntimeData().setRenderTargetMode;
	auto& stateUpdateFlags = shadowState->GetRuntimeData().stateUpdateFlags;

	// Backup original render targets.
	for (uint i = 0; i < 4; i++)
		forwardRenderTargets[i] = renderTargets[i];

	// Dirty from last frame: SRTM_CLEAR makes the engine's next state flush call ClearRenderTargetView once per target. On the render
	// graph the Prepass anchor's pass clears them instead (ORGDeferredClears), so they are bound without a clear.
	const auto mode = ORGDeferredClears::Get().TakeClears() ? RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR : RE::BSGraphics::SetRenderTargetMode::SRTM_CLEAR;
	for (uint i = 2; i < 8; i++) {
		renderTargets[i] = kTargets[i];  // We must use unused targets to be indexable
		setRenderTargetMode[i] = mode;
	}

	stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	deferredPass = true;

	{
		auto context = globals::d3d::context;

		ID3D11Buffer* buffers[1] = { *CS_ENGINE_READ(BoundState, BoundState, globals::game::perFrame).get() };
		context->CSSetConstantBuffers(12, 1, buffers);
	}

	PrepassPasses();

	OverrideBlendStates();
}

void Deferred::DeferredPasses()
{
	ZoneScoped;
	const GpuFrameTimer::Section gpuSection("World: deferred lighting");
	CS_GPU_ZONE(globals::state->tracyCtx, "Deferred");

	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	auto context = globals::d3d::context;

	// Native's RenderWorld binds no engine buffer: its passes take the per-frame block from the frame camera.
	if (!RenderGraph::Engine::Native::WorldPass::InRenderWorld()) {
		ID3D11Buffer* buffers[1] = { *CS_ENGINE_READ(BoundState, BoundState, globals::game::perFrame) };
		context->CSSetConstantBuffers(12, 1, buffers);
	}

	auto specular = renderer->GetRuntimeData().renderTargets[SPECULAR];
	auto albedo = renderer->GetRuntimeData().renderTargets[ALBEDO];
	auto normalRoughness = renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS];
	auto masks = renderer->GetRuntimeData().renderTargets[MASKS];
	auto masks2 = renderer->GetRuntimeData().renderTargets[MASKS2];

	auto main = renderer->GetRuntimeData().renderTargets[forwardRenderTargets[0]];
	auto normals = renderer->GetRuntimeData().renderTargets[forwardRenderTargets[2]];
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	// Publish the finished opaque depth before any post-geometry pass reads it. The z-prepass
	// depth omits alpha-tested geometry (rocks, cliffs, road edges), so SSGI, SSS and the
	// composite would otherwise see the background where those objects stand. Water also
	// samples this copy for edge fade and refraction.
	auto finalDepthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	// CS_ORG_ENGINE_SKELETON: the copy is a graph pass here; otherwise (or when it did not run) D3D11 copies.
	// Engine target fields can be tripwire handles: DXVK takes the wrapped objects.
	using RenderGraph::Engine::Tripwire::Unwrap;
	if (!RenderGraph::Engine::Skeleton::CopyPostZPrepassDepth())
		context->CopyResource(Unwrap(finalDepthCopy.texture), Unwrap(depth.texture));
	sceneDepthFinal = true;
	// The render graph's passes here, before the D3D11 passes below read what they write.
	FrameAnchors::Run(FrameAnchors::Anchor::DeferredPasses);

	// The pages the terrain shaders sample next frame: nothing is bound as a depth target here.
	if (globals::features::extendedMaterials.loaded)
		globals::features::extendedMaterials.terrainVT.DispatchFeedback(Unwrap(REX::W32::AsReal(finalDepthCopy.depthSRV)));
	auto reflectance = renderer->GetRuntimeData().renderTargets[REFLECTANCE];

	auto motionVectors = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];

	bool interior = Util::IsInterior();

	auto& skylighting = globals::features::skylighting;

	auto& ssgi = globals::features::screenSpaceGI;
	if (ssgi.loaded) {
		ZoneScopedN("CS.Deferred.SSGI");
		ssgi.DrawSSGI();
	}
	auto [ssgi_ao, ssgi_y, ssgi_cocg, ssgi_gi_spec] = ssgi.GetOutputTextures();

	auto dispatchCount = Util::RenderDispatchCount();

	auto& sss = globals::features::subsurfaceScattering;
	if (sss.loaded) {
		ZoneScopedN("CS.Deferred.SSS");
		sss.DrawSSS();
	}

	auto& dynamicCubemaps = globals::features::dynamicCubemaps;
	if (dynamicCubemaps.loaded) {
		ZoneScopedN("CS.Deferred.UpdateCubemap");
		dynamicCubemaps.UpdateCubemap();
	}

	auto& ibl = globals::features::ibl;

	auto& physSky = globals::features::physicalSky;

	// Matches SKYLIGHTING_COVERAGE_REGISTER in DeferredCompositeCS.hlsl; t16-t20 are physical sky
	constexpr UINT SKYLIGHTING_COVERAGE_SLOT = 21;

	// Deferred Composite
	{
		CS_GPU_ZONE(globals::state->tracyCtx, "Deferred Composite");

		ZoneScopedN("CS.Deferred.CompositeInputs");
		ID3D11ShaderResourceView* skylightingProbes = skylighting.loaded ? skylighting.ProbeArraySRV() : nullptr;
		const std::array<ID3D11ShaderResourceView*, 16> srvs{
			Unwrap(specular.SRV),                                                                 // t0  SpecularTexture
			Unwrap(albedo.SRV),                                                                   // t1  AlbedoTexture
			Unwrap(normalRoughness.SRV),                                                          // t2  NormalRoughnessTexture
			Unwrap(masks.SRV),                                                                    // t3  MasksTexture
			dynamicCubemaps.loaded ? Util::GetCurrentSceneDepthSRV(false) : nullptr,              // t4  DepthTexture (24/32-bit; HLSL type baked at compile via TERRAIN_BLENDING)
			dynamicCubemaps.loaded ? Unwrap(reflectance.SRV) : nullptr,                           // t5  ReflectanceTexture
			dynamicCubemaps.loaded ? dynamicCubemaps.envTexture->srv.get() : nullptr,             // t6  EnvTexture
			dynamicCubemaps.loaded ? dynamicCubemaps.envReflectionsTexture->srv.get() : nullptr,  // t7  EnvReflectionsTexture
			skylightingProbes,                                                                    // t8  SkylightingProbeArray (read under SKYLIGHTING alone)
			Unwrap(masks2.SRV),                                                                   // t9  Masks2Texture (vertexAO in .x)
			ssgi_ao,                                                                              // t10 SsgiAoTexture
			ssgi_y,                                                                               // t11 SsgiYTexture
			ssgi_cocg,                                                                            // t12 SsgiCoCgTexture
			ssgi_gi_spec,                                                                         // t13 SsgiSpecularTexture
			ibl.loaded ? ibl.EnvIBLSRV() : nullptr,                                               // t14 EnvIBLTexture
			ibl.loaded ? ibl.SkyIBLSRV() : nullptr,                                               // t15 SkyIBLTexture
		};
		const auto clouds = physSky.loaded ? ORGVolumetricClouds::CurrentViews(physSky) : std::array<ID3D11ShaderResourceView*, 2>{};
		ID3D11ShaderResourceView* physSkySrvs[5]{
			physSky.loaded ? physSky.texApLut->srv.get() : nullptr,                                    // t16
			physSky.loaded ? physSky.texApShadow->srv.get() : nullptr,                                 // t17
			clouds[0],                                                                                 // t18
			clouds[1],                                                                                 // t19
			physSky.loaded && physSky.texShadowVolume ? physSky.texShadowVolume->srv.get() : nullptr,  // t20
		};
		const std::array<ID3D11ShaderResourceView*, 2> skylightingCoverageSrvs{
			skylighting.loaded ? skylighting.ProbeCoverageSRV() : nullptr,  // t21 SkylightingProbeCoverage
			skylighting.loaded ? skylighting.ZenithSRV() : nullptr,         // t22 SkylightingZenithDepth
		};

		// The render graph's passes here, after the D3D11 SSGI, SSS and cubemap update; the ORG composite among them.
		// The D3D11 dispatch below runs only outside graph mode.
		auto& orgComposite = ORGDeferredComposite::Get();
		orgComposite.SetFrame({ .interior = interior,
			.ssgiSpecular = ssgi.loaded && ssgi.FrameSpecularGI(),
			.main = static_cast<std::uint32_t>(forwardRenderTargets[0]),
			.normals = static_cast<std::uint32_t>(forwardRenderTargets[2]),
			.groupsX = dispatchCount.x,
			.groupsY = dispatchCount.y,
			.views = srvs,
			.skylightingCoverage = skylightingCoverageSrvs });
		FrameAnchors::Run(FrameAnchors::Anchor::DeferredComposite);

		if (orgComposite.Lagged()) {
			static Util::ReasonLog s_lag("[ORG] Deferred composite: the composite lags (its stage's schedule does not hold it yet); nothing composites this frame");
			s_lag.Report("first build");
		} else if (orgComposite.Composited()) {
			// The graph composited.
		} else if (RenderGraph::Engine::GraphMode()) {
			// The engine context cannot run a CS dispatch in graph mode (native has none to run it on).
			RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::Refused, RenderGraph::Frame::SegmentId::Count,
				fmt::format("the deferred composite could not run on the graph: {}", orgComposite.Refusal()));
		} else {
			ID3D11SamplerState* samplers[]{
				dynamicCubemaps.loaded ? linearSampler : nullptr,
				physSky.loaded ? physSky.sampSv.get() : nullptr,
			};
			context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);

			context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			context->CSSetShaderResources(static_cast<UINT>(srvs.size()), ARRAYSIZE(physSkySrvs), physSkySrvs);
			context->CSSetShaderResources(SKYLIGHTING_COVERAGE_SLOT, static_cast<UINT>(skylightingCoverageSrvs.size()), skylightingCoverageSrvs.data());
			globals::features::viewAtmosphere.Bind(true);

			ID3D11UnorderedAccessView* uavs[3]{ Unwrap(main.UAV), Unwrap(normals.UAV), Unwrap(motionVectors.UAV) };
			context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

			auto shader = interior ? GetComputeMainCompositeInterior() : GetComputeMainComposite();
			context->CSSetShader(shader, nullptr, 0);

			{
				CS_GPU_ZONE(globals::state->tracyCtx, "Deferred Composite - Dispatch");
				globals::profiler->BeginPass("DeferredComposite");
				context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
				globals::profiler->EndPass();
			}
		}
	}

	// Clear
	{
		ID3D11ShaderResourceView* views[21]{};
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);
		context->CSSetShaderResources(SKYLIGHTING_COVERAGE_SLOT, 2, views);

		ID3D11UnorderedAccessView* uavs[3]{ nullptr, nullptr, nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		ID3D11Buffer* buffers[1] = { nullptr };
		context->CSSetConstantBuffers(12, 1, buffers);

		ID3D11SamplerState* samplers[2]{ nullptr, nullptr };
		context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);

		context->CSSetShader(nullptr, nullptr, 0);
	}

	if (dynamicCubemaps.loaded) {
		ZoneScopedN("CS.Deferred.CubemapPostDeferred");
		dynamicCubemaps.PostDeferred();
	}

	if (globals::features::effects11.loaded) {
		ZoneScopedN("CS.Deferred.Effects11");
		globals::features::effects11.DrawVolumetricRays();
		globals::features::effects11.DrawSunRays();
	}

	// The render graph's passes here, after the composite: Effects11's rays in graph mode.
	FrameAnchors::Run(FrameAnchors::Anchor::PostComposite);
}

void Deferred::EndDeferred()
{
	if (!deferredPass)
		return;

	// Native's RenderWorld wrote no targets into the shadow state (StartDeferred), so it restores none.
	const bool shadowState = !RenderGraph::Engine::Native::WorldPass::InRenderWorld();
	if (shadowState) {
		auto& runtime = CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState)->GetRuntimeData();
		// Do not render to our targets past this point
		for (uint i = 0; i < 4; i++)
			runtime.renderTargets[i] = forwardRenderTargets[i];
		for (uint i = 4; i < 8; i++)
			runtime.renderTargets[i] = RE::RENDER_TARGET::kNONE;
	}

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	DeferredPasses();  // Perform deferred passes and composite forward buffers

	if (shadowState)
		CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState)->GetRuntimeData().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	deferredPass = false;

	ResetBlendStates();
}

void Deferred::OverrideBlendStates()
{
	auto blendStates = BlendStates::GetSingleton();

	static std::once_flag setup;
	std::call_once(setup, [&]() {
		auto device = globals::d3d::device;

		for (int a = 0; a < 7; a++) {
			for (int b = 0; b < 2; b++) {
				for (int c = 0; c < 13; c++) {
					for (int d = 0; d < 2; d++) {
						forwardBlendStates[a][b][c][d] = blendStates->a[a][b][c][d];

						if (forwardBlendStates[a][b][c][d]) {
							D3D11_BLEND_DESC blendDesc;
							forwardBlendStates[a][b][c][d]->GetDesc(&blendDesc);

							blendDesc.IndependentBlendEnable = true;

							// Default to original blending method
							for (int i = 1; i < 8; i++) {
								blendDesc.RenderTarget[i].BlendEnable = blendDesc.RenderTarget[0].BlendEnable;
								blendDesc.RenderTarget[i].SrcBlend = blendDesc.RenderTarget[0].SrcBlend;
								blendDesc.RenderTarget[i].DestBlend = blendDesc.RenderTarget[0].DestBlend;
								blendDesc.RenderTarget[i].BlendOp = blendDesc.RenderTarget[0].BlendOp;
								blendDesc.RenderTarget[i].SrcBlendAlpha = blendDesc.RenderTarget[0].SrcBlendAlpha;
								blendDesc.RenderTarget[i].DestBlendAlpha = blendDesc.RenderTarget[0].DestBlendAlpha;
								blendDesc.RenderTarget[i].BlendOpAlpha = blendDesc.RenderTarget[0].BlendOpAlpha;
								blendDesc.RenderTarget[i].RenderTargetWriteMask = blendDesc.RenderTarget[0].RenderTargetWriteMask;
							}

							// Normals and motion vectors must use alpha blending
							for (int i = 1; i < 3; i++) {
								blendDesc.RenderTarget[i].BlendEnable = blendDesc.RenderTarget[0].BlendEnable;
								blendDesc.RenderTarget[i].SrcBlend = D3D11_BLEND_SRC_ALPHA;
								blendDesc.RenderTarget[i].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
								blendDesc.RenderTarget[i].BlendOp = D3D11_BLEND_OP_ADD;
								blendDesc.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
								blendDesc.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
								blendDesc.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
								blendDesc.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
							}

							DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, &deferredBlendStates[a][b][c][d]));
						} else {
							deferredBlendStates[a][b][c][d] = nullptr;
						}
					}
				}
			}
		}
	});

	// Set modified blend states
	for (int a = 0; a < 7; a++) {
		for (int b = 0; b < 2; b++) {
			for (int c = 0; c < 13; c++) {
				for (int d = 0; d < 2; d++) {
					blendStates->a[a][b][c][d] = deferredBlendStates[a][b][c][d];
				}
			}
		}
	}

	CS_ENGINE_READ(Shaders, RecordTime, globals::game::stateUpdateFlags)->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
}

void Deferred::ResetBlendStates()
{
	auto blendStates = BlendStates::GetSingleton();

	// Restore modified blend states
	for (int a = 0; a < 7; a++) {
		for (int b = 0; b < 2; b++) {
			for (int c = 0; c < 13; c++) {
				for (int d = 0; d < 2; d++) {
					blendStates->a[a][b][c][d] = forwardBlendStates[a][b][c][d];
				}
			}
		}
	}

	CS_ENGINE_READ(Shaders, Other, globals::game::stateUpdateFlags)->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
}

template <typename T>
void Deferred::SetShadowCascadeParameters(T& lightData, DirectionalShadowLightData& dd, const RE::BSShadowDirectionalLight& sun)
{
	const auto count = std::min(lightData.shadowmapDescriptors.size(), static_cast<uint32_t>(std::size(dd.ShadowProj)));
	for (uint32_t i = 0; i < count; i++) {
		auto proj = DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(&lightData.shadowmapDescriptors[i].lightTransform));
		DirectX::XMStoreFloat4x4(&dd.ShadowProj[i], proj);

		DirectX::XMMATRIX invProj = DirectX::XMMatrixInverse(nullptr, proj);
		DirectX::XMStoreFloat4x4(&dd.InvShadowProj[i], invProj);
	}

	constexpr auto distant = static_cast<uint32_t>(std::extent_v<decltype(dd.ShadowProj)>);
	if (sun.shadowMapCount > distant && lightData.shadowmapDescriptors.size() > distant) {
		dd.DistantEndSplit = sun.GetShadowDirectionalLightRuntimeData().endSplitDistances[distant];
		dd.DistantShadowProj = *reinterpret_cast<const DirectX::XMFLOAT4X4*>(&lightData.shadowmapDescriptors[distant].lightTransform);
	}
}

bool Deferred::GetDirectionalShadowLightData(DirectionalShadowLightData& a_out)
{
	ZoneScoped;
	// Native's render side reads the casters' light set, made on the game side after the maps' bookkeeping.
	if (const auto* set = DCLF::Features::Shadows::Native::RenderSet(); set && !Snapshot::EngineReads::InCapture()) {
		if (!set->sun.light)
			return false;
		DirectionalShadowLightData dd{};
		dd.EndSplitDistances = float2{ set->sun.end[0], set->sun.end[1] };
		dd.StartSplitDistances = float2{ set->sun.start[0], set->sun.start[1] };
		const auto count = std::min(set->sun.descriptors.size(), std::size(dd.ShadowProj));
		for (std::size_t i = 0; i < count; i++) {
			const auto proj = DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(set->sun.descriptors[i].lightTransform.data()));
			DirectX::XMStoreFloat4x4(&dd.ShadowProj[i], proj);
			DirectX::XMStoreFloat4x4(&dd.InvShadowProj[i], DirectX::XMMatrixInverse(nullptr, proj));
		}
		constexpr auto distant = std::size(dd.ShadowProj);
		if (set->sun.maps > distant && set->sun.descriptors.size() > distant) {
			dd.DistantEndSplit = set->sun.end[distant];
			std::memcpy(&dd.DistantShadowProj, set->sun.descriptors[distant].lightTransform.data(), sizeof(dd.DistantShadowProj));
		}
		a_out = dd;
		return true;
	}
	auto* shadowSceneNode = CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState)->shadowSceneNode[0];
	if (!shadowSceneNode)
		return false;

	auto* sunShadowLight = shadowSceneNode->GetRuntimeData().sunShadowDirLight;
	if (!sunShadowLight)
		return false;

	DirectionalShadowLightData dd{};
	auto& dirData = sunShadowLight->GetShadowDirectionalLightRuntimeData();
	dd.EndSplitDistances = float2{ dirData.endSplitDistances[0], dirData.endSplitDistances[1] };
	dd.StartSplitDistances = float2{ dirData.startSplitDistances[0], dirData.startSplitDistances[1] };

	SetShadowCascadeParameters(sunShadowLight->GetRuntimeData(), dd, *sunShadowLight);
	a_out = dd;
	return true;
}

Deferred::DirectionalShadowLatch Deferred::LatchDirectionalShadow()
{
	DirectionalShadowLatch latch;
	if (!globals::deferred || !globals::deferred->GetDirectionalShadowLightData(latch.light))
		return latch;
	latch.lit = true;
	latch.map = globals::deferred->GetDirectionalShadowMap();
	return latch;
}

namespace
{
	// The last sun shadow record. t98 is written from it every frame, so a frame with no sun shadow light keeps the last one.
	Deferred::DirectionalShadowLightData g_lastDirectionalShadow{};
}

void Deferred::CopyShadowLightData()
{
	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "CopyShadowLightData");
	if (DirectionalShadowLightData dd{}; GetDirectionalShadowLightData(dd)) {
		g_lastDirectionalShadow = dd;
		directionalShadowDataFrame = globals::state->frameCount;
	} else
		directionalShadowDataFrame = UINT32_MAX;

	// Written every frame, so DCLF's mirror always holds it. A frame with no sun shadow light keeps the last record.
	auto context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	DX::ThrowIfFailed(context->Map(directionalShadowLights->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	memcpy(mapped.pData, &g_lastDirectionalShadow, sizeof(DirectionalShadowLightData));
	context->Unmap(directionalShadowLights->resource.get(), 0);

	ID3D11ShaderResourceView* srv = directionalShadowLights->srv.get();
	context->PSSetShaderResources(98, 1, &srv);
}

void Deferred::CaptureDirectionalShadowMap(ID3D11ShaderResourceView* a_shadowMap)
{
	directionalShadowMap = nullptr;
	directionalShadowMapFrame = UINT32_MAX;
	if (!globals::state->HasDirectionalShadows())
		return;

	winrt::com_ptr<ID3D11ShaderResourceView> shadowMap;
	shadowMap.copy_from(a_shadowMap);
	if (!shadowMap)
		return;

	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	shadowMap->GetDesc(&desc);
	if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DARRAY || desc.Texture2DArray.ArraySize < 2)
		return;

	directionalShadowMap = std::move(shadowMap);
	directionalShadowMapFrame = globals::state->frameCount;
}

ID3D11ShaderResourceView* Deferred::GetDirectionalShadowMap() const
{
	const auto frame = globals::state->frameCount;
	if (directionalShadowDataFrame != frame || !globals::state->HasDirectionalShadows())
		return nullptr;
	if (directionalShadowMapFrame == frame)
		return directionalShadowMap.get();
	// Sunlit interiors can render cascades without drawing the vanilla shadow mask.
	return Util::IsInterior() ? GetSunCascadeDepth() : nullptr;
}

void Deferred::ClearShaderCache()
{
	if (mainCompositeCS) {
		mainCompositeCS->Release();
		mainCompositeCS = nullptr;
	}
	if (mainCompositeInteriorCS) {
		mainCompositeInteriorCS->Release();
		mainCompositeInteriorCS = nullptr;
	}
}

void Deferred::Hooks::PostWater_SetCamera::thunk(void* graphicsState, RE::NiCamera* camera, uint32_t flags)
{
	func(graphicsState, camera, flags);
	globals::features::viewAtmosphere.CompositeAfterWater();
}

void Deferred::Hooks::InstallPostWaterHook()
{
	const auto address = REL::RelocationID(99939, 106584).address();
	DWORD64 imageBase = 0;
	const auto* entry = RtlLookupFunctionEntry(address, &imageBase, nullptr);
	if (!entry) {
		logger::error("Deferred post-water function bounds were not found; retaining existing composition.");
		return;
	}
	constexpr std::array<uint8_t, 19> pattern = { 0x48, 0x8B, 0x53, 0x10, 0x48, 0x8D, 0x0D, 0, 0, 0, 0, 0x44, 0x8B, 0xC7, 0xE8, 0, 0, 0, 0 };
	std::uintptr_t callSite = 0;
	for (auto p = address; p + pattern.size() <= imageBase + entry->EndAddress; ++p) {
		const auto* bytes = reinterpret_cast<const uint8_t*>(p);
		bool match = true;
		for (size_t i = 0; i < pattern.size(); ++i)
			if ((i < 7 || (i >= 11 && i < 15)) && bytes[i] != pattern[i])
				match = false;
		if (!match)
			continue;
		if (callSite) {
			logger::error("Deferred post-water boundary is ambiguous; retaining existing composition.");
			return;
		}
		callSite = p + 14;
	}
	if (!callSite) {
		logger::error("Deferred post-water boundary was not found; retaining existing composition.");
		return;
	}
	const auto cameraTarget = callSite + 5 + *reinterpret_cast<const int32_t*>(callSite + 1);
	if (cameraTarget != REL::RelocationID(75694, 77503).address()) {
		logger::error("Deferred post-water camera call was modified; retaining existing composition.");
		return;
	}
	stl::write_thunk_call<PostWater_SetCamera>(callSite);
	NativeHooks::ReplacedBy<PostWater_SetCamera>("the world's passes (Native::RenderWorld)");
	globals::deferred->postWaterHookInstalled = true;
}

std::vector<std::pair<const char*, const char*>> Deferred::CompositeDefines(bool a_interior, bool a_ssgiSpecular)
{
	std::vector<std::pair<const char*, const char*>> defines;

	if (a_interior)
		defines.push_back({ "INTERIOR", nullptr });

	if (globals::features::dynamicCubemaps.loaded)
		defines.push_back({ "DYNAMIC_CUBEMAPS", nullptr });

	// Interiors have no sky to occlude.
	if (!a_interior && globals::features::skylighting.loaded)
		defines.push_back({ "SKYLIGHTING", nullptr });

	if (globals::features::screenSpaceGI.loaded) {
		defines.push_back({ "SSGI", nullptr });
		if (a_ssgiSpecular)
			defines.push_back({ "SSGI_SPECULAR", nullptr });
	}

	if (globals::features::ibl.loaded)
		defines.push_back({ "IBL", nullptr });

	// TERRAIN_BLENDING flips DepthTexture's HLSL type from `Texture2D<unorm float>`
	// (R24_UNORM_X8_TYPELESS game depth) to `Texture2D<float>` (R32_FLOAT blendedDepth).
	if (globals::features::terrainBlending.loaded)
		defines.push_back({ "TERRAIN_BLENDING", nullptr });

	return defines;
}

ID3D11ComputeShader* Deferred::GetComputeMainComposite()
{
	const bool ssgiSpecular = globals::features::screenSpaceGI.FrameSpecularGI();
	if (ssgiSpecular != mainCompositeSsgiSpecular) {
		mainCompositeSsgiSpecular = ssgiSpecular;
		if (mainCompositeCS) {
			mainCompositeCS->Release();
			mainCompositeCS = nullptr;
		}
	}

	if (!mainCompositeCS) {
		logger::debug("Compiling DeferredCompositeCS");
		auto defines = CompositeDefines(false, ssgiSpecular);
		// Only the D3D11 composite binds the physical sky's t16-t20, so the define stays out of CompositeDefines (the ORG composite's).
		if (globals::features::physicalSky.loaded)
			defines.push_back({ "PHYSICAL_SKY", nullptr });
		mainCompositeCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DeferredCompositeCS.hlsl", defines, "cs_5_0"));
	}
	return mainCompositeCS;
}

ID3D11ComputeShader* Deferred::GetComputeMainCompositeInterior()
{
	const bool ssgiSpecular = globals::features::screenSpaceGI.FrameSpecularGI();
	if (ssgiSpecular != mainCompositeInteriorSsgiSpecular) {
		mainCompositeInteriorSsgiSpecular = ssgiSpecular;
		if (mainCompositeInteriorCS) {
			mainCompositeInteriorCS->Release();
			mainCompositeInteriorCS = nullptr;
		}
	}

	if (!mainCompositeInteriorCS) {
		logger::debug("Compiling DeferredCompositeCS INTERIOR");
		mainCompositeInteriorCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DeferredCompositeCS.hlsl", CompositeDefines(true, ssgiSpecular), "cs_5_0"));
	}
	return mainCompositeInteriorCS;
}

void Deferred::Hooks::Main_RenderShadowMaps::thunk()
{
	if (PluginsOnly::active)
		return;
	NativeHooks::Fired<Main_RenderShadowMaps>();
	globals::state->DispatchSceneTransitions();
	// Pair setup and cleanup even if the toggle changes during rendering.
	const bool enabled = globals::shaderCache->IsEnabled();
	if (enabled)
		Feature::ForEachLoadedFeature("PreShadowMaps", [](Feature* feature) { feature->PreShadowMaps(); }, true, &Feature::WantsPreShadowMapsHook);
	std::optional<GpuFrameTimer::Section> gpuSection("Shadow maps");
	// DCLF's pre-hook: the scene graph and the main culling are final here, the shadow views are drawn
	// inside the call, and the main accumulator's passes are complete only once it returns.
	globals::features::drawcallLimitFix.BeforeShadowMaps();
	// The occlusion maps DCLF draws this frame, set up and cleared before the engine's shadow maps (whose state
	// setup follows): DCLF's shadow epoch below draws them with the shadow views.
	globals::features::skylighting.RenderOcclusionAtShadowMaps();
	globals::features::drawcallLimitFix.RenderPrecipitationAtShadowMaps();
	// CS renders the kept lights' shadow maps itself where it drives the frame (DCLF's Features/Shadows/Native).
	if (RenderGraph::Engine::DrivesFrame())
		DCLF::Features::Shadows::Native::RenderShadowMaps();
	else
		func();
	globals::features::drawcallLimitFix.AfterShadowMaps();
	gpuSection.reset();
	if (enabled)
		Feature::ForEachLoadedFeature("PostShadowMaps", [](Feature* feature) { feature->PostShadowMaps(); }, true, &Feature::WantsPostShadowMapsHook);
	globals::deferred->EarlyPrepasses();
	// Main's depth pass comes next. It has a section of its own only with Terrain Blending, whose hook wraps it.
	GpuFrameTimer::NameSection("Before the world (depth prepass)");
};

void Deferred::Hooks::Main_RenderWorld::thunk(bool a1)
{
	NativeHooks::Fired<Main_RenderWorld>();
	std::optional<GpuFrameTimer::Section> gpuSection("World: setup");
	auto* const state = globals::state;
	state->DispatchSceneTransitions();
	state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
	state->inWorld = true;
	// Native drives Main::RenderWorld's work itself; the engine's function is not entered.
	if (RenderGraph::Engine::DrivesFrame())
		RenderGraph::Engine::Native::RenderWorld(a1);
	else
		func(a1);

	state->inWorld = false;
	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
	gpuSection.reset();
	// System D3D11 has no post-processing hook (Upscaling's), so its post-processing is in this section.
	GpuFrameTimer::NameSection("After the world (post-processing, interface)");
};

void Deferred::WorldStart()
{
	if (globals::shaderCache->IsEnabled() && globals::state->inWorld) {
		// Here is where the first opaque objects start rendering
		GpuFrameTimer::NameSection("World: opaque, sky and decals");
		StartDeferred();
		if (globals::features::drawcallLimitFix.loaded)
			globals::features::drawcallLimitFix.BeforeOpaquePass();
	}
}

void Deferred::Hooks::Main_RenderWorld_Start::thunk(RE::BSBatchRenderer* This, uint32_t StartRange, uint32_t EndRanges, uint32_t RenderFlags, int GeometryGroup)
{
	globals::deferred->WorldStart();
	func(This, StartRange, EndRanges, RenderFlags, GeometryGroup);  // RenderBatches
};

void Deferred::WorldOpaqueEnd(const std::function<void()>* a_decals)
{
	if (globals::shaderCache->IsEnabled() && globals::state->inWorld) {
		// The opaque batches are done: DCLF draws its objects where the engine would have, before anything
		// that blends onto or tests against them.
		if (globals::features::drawcallLimitFix.loaded)
			globals::features::drawcallLimitFix.AfterOpaquePass();

		auto& terrainBlending = globals::features::terrainBlending;
		// Defer terrain rendering until after everything else
		if ((terrainBlending.loaded && terrainBlending.FrameEnabled()) || terrainBlending.useTerrainVT) {
			terrainBlending.RenderTerrainBlendingPasses();
		}
	}

	// Deferred blended decals
	if (a_decals)
		(*a_decals)();

	EndDeferred();

	// Copy depth from before water, unless DeferredPasses already did
	if (!sceneDepthFinal) {
		auto renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);
		auto context = globals::d3d::context;

		auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		auto depthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];

		// Engine target fields can be tripwire handles: DXVK takes the wrapped objects.
		context->CopyResource(RenderGraph::Engine::Tripwire::Unwrap(depthCopy.texture), RenderGraph::Engine::Tripwire::Unwrap(depth.texture));
	}

	// The main pass's membrane group (FUN_1414b3d50) follows the blended decals. In graph modes DCLF draws the world's membranes here.
	if (globals::shaderCache->IsEnabled() && globals::state->inWorld && globals::features::drawcallLimitFix.loaded && RenderGraph::Engine::GraphMode())
		globals::features::drawcallLimitFix.DrawMembranes();

	// After this point, water starts rendering
	if (globals::state->inWorld)
		GpuFrameTimer::NameSection("World: water, effects and transparents");
}

void Deferred::Hooks::Main_RenderWorld_BlendedDecals::thunk(RE::BSShaderAccumulator* This, uint32_t RenderFlags)
{
	// Every scene the engine draws comes through here: first person, reflections, another plugin's. Only the main world pass ends here.
	if (!globals::state->inWorld) {
		func(This, RenderFlags);
		return;
	}
	const std::function<void()> decals = [&] { func(This, RenderFlags); };
	globals::deferred->WorldOpaqueEnd(&decals);
};

void Deferred::BeginReflectionFace(bool a_prepasses)
{
	if (a_prepasses)
		ReflectionsPrepasses();
	globals::state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections);
}

void Deferred::EndReflectionFace()
{
	globals::features::viewAtmosphere.Unbind();
	globals::state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections);
}

void Deferred::Hooks::BSCubeMapCamera_RenderCubemap::thunk(RE::NiAVObject* camera, int a2, bool a3, bool a4, bool a5)
{
	const GpuFrameTimer::Section gpuSection("Reflections");
	auto deferred = globals::deferred;
	deferred->BeginReflectionFace();
	func(camera, a2, a3, a4, a5);
	deferred->EndReflectionFace();
}

void Deferred::Hooks::Main_RenderFirstPersonView::thunk(bool a1, bool a2)
{
	NativeHooks::Fired<Main_RenderFirstPersonView>();
	const GpuFrameTimer::Section gpuSection("First person");
	auto* const state = globals::state;
	state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
	// Native draws first person itself; the engine's function is not entered.
	if (RenderGraph::Engine::DrivesFrame())
		RenderGraph::Engine::Native::RenderFirstPersonView();
	else
		func(a1, a2);
	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
}

void Deferred::Hooks::Renderer_ResetState::thunk(void* This)
{
	func(This);
	VanillaBinding::BindSharedConstantBuffers();
}
