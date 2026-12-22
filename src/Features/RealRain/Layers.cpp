#include "Features/RealRain.h"

#include "Features/ExponentialHeightFog.h"
#include "Features/PhysicalSky.h"
#include "Features/RealRain/ORGRealRain.h"
#include "Features/Skylighting.h"
#include "State.h"
#include "Utils/D3D.h"

// Rain shells, kept apart from RealRain.cpp: PhysicalSky.h and the Effects 11 headers both declare a TextureManager

void RealRain::ClearShaderCache()
{
	layerRecompileRequested = true;
}

void RealRain::Prepass()
{
	if (!ORGRealRain::On())
		return;
	auto& port = ORGRealRain::Get();
	if (layerRecompileRequested.exchange(false))
		port.ClearShaderCache();
	port.Prepass();
}

void RealRain::UpdateLayerShaders(bool a_shells, bool a_curtains)
{
	if (layerRecompileRequested.exchange(false)) {
		layerShaders.Cancel();
		layersVS = nullptr;
		layersPS = nullptr;
		shellFieldsVS = nullptr;
		shellFieldsPS = nullptr;
		curtainsVS = nullptr;
		curtainsTracePS = nullptr;
		curtainsCompositePS = nullptr;
		skyTableVS = nullptr;
		skyTablePS = nullptr;
		shellShadersQueued = false;
		curtainShadersQueued = false;
		skyTableShadersQueued = false;
		layerShadersChecked = true;
	}
	layerShaders.Publish();

	// String literals only: the queue keeps the pointers until each compile runs
	Util::AsyncShaderSet::Defines defines;
	if (globals::features::physicalSky.loaded)
		defines.emplace_back("PHYSICAL_SKY", "");
	if (globals::features::exponentialHeightFog.loaded)
		defines.emplace_back("EXP_HEIGHT_FOG", "");
	if ((a_shells || a_curtains) && !skyTableShadersQueued) {
		constexpr auto skyTablePath = L"Data\\Shaders\\RealRain\\DropSkyLight.hlsl";
		layerShaders.Add(skyTableVS, skyTablePath, defines);
		layerShaders.Add(skyTablePS, skyTablePath, defines);
		skyTableShadersQueued = true;
		layerShadersChecked = false;
	}
	if (a_shells && !shellShadersQueued) {
		constexpr auto layersPath = L"Data\\Shaders\\RealRain\\Layers.hlsl";
		layerShaders.Add(layersVS, layersPath, defines);
		layerShaders.Add(layersPS, layersPath, defines);
		auto fieldDefines = defines;
		fieldDefines.emplace_back("SHELL_FIELDS", "");
		layerShaders.Add(shellFieldsVS, layersPath, fieldDefines);
		layerShaders.Add(shellFieldsPS, layersPath, std::move(fieldDefines));
		shellShadersQueued = true;
		layerShadersChecked = false;
	}
	if (a_curtains && !curtainShadersQueued) {
		constexpr auto curtainsPath = L"Data\\Shaders\\RealRain\\Curtains.hlsl";
		auto traceDefines = defines;
		traceDefines.emplace_back("CURTAINS_TRACE", "");
		auto compositeDefines = defines;
		compositeDefines.emplace_back("CURTAINS_COMPOSITE", "");
		layerShaders.Add(curtainsVS, curtainsPath, defines);
		layerShaders.Add(curtainsTracePS, curtainsPath, std::move(traceDefines));
		layerShaders.Add(curtainsCompositePS, curtainsPath, std::move(compositeDefines));
		curtainShadersQueued = true;
		layerShadersChecked = false;
	}

	if (layerShadersChecked || layerShaders.Pending())
		return;
	layerShadersChecked = true;
	if (shellShadersQueued) {
		if (layersVS && layersPS && shellFieldsVS && shellFieldsPS) {
			Util::SetResourceName(layersVS.get(), "RealRain::LayersVS");
			Util::SetResourceName(layersPS.get(), "RealRain::LayersPS");
			Util::SetResourceName(shellFieldsVS.get(), "RealRain::ShellFieldsVS");
			Util::SetResourceName(shellFieldsPS.get(), "RealRain::ShellFieldsPS");
		} else {
			logger::warn("[Real Rain] Rain shell shaders failed to compile, rain shells disabled");
			layersVS = nullptr;
			layersPS = nullptr;
			shellFieldsVS = nullptr;
			shellFieldsPS = nullptr;
		}
	}
	if (skyTableShadersQueued) {
		if (skyTableVS && skyTablePS) {
			Util::SetResourceName(skyTableVS.get(), "RealRain::DropSkyTableVS");
			Util::SetResourceName(skyTablePS.get(), "RealRain::DropSkyTablePS");
		} else {
			logger::warn("[Real Rain] Drop sky table shaders failed to compile, rain shells and curtains disabled");
			skyTableVS = nullptr;
			skyTablePS = nullptr;
		}
	}
	if (curtainShadersQueued) {
		if (curtainsVS && curtainsTracePS && curtainsCompositePS) {
			Util::SetResourceName(curtainsVS.get(), "RealRain::CurtainsVS");
			Util::SetResourceName(curtainsTracePS.get(), "RealRain::CurtainsTracePS");
			Util::SetResourceName(curtainsCompositePS.get(), "RealRain::CurtainsCompositePS");
		} else {
			logger::warn("[Real Rain] Rain curtain shaders failed to compile, rain curtains disabled");
			curtainsVS = nullptr;
			curtainsTracePS = nullptr;
			curtainsCompositePS = nullptr;
		}
	}
}

void RealRain::BindRainResources(RainResourceSlots& a_saved)
{
	const auto view = [](const auto& a_resource) -> ID3D11ShaderResourceView* { return a_resource ? a_resource->srv.get() : nullptr; };
	std::array<std::pair<UINT, ID3D11ShaderResourceView*>, std::tuple_size_v<RainResourceSlots>> bindings{};
	size_t count = 0;
	// Registers from PhysicalSky/Common.hlsli
	if (auto& sky = globals::features::physicalSky; sky.IsRendering()) {
		for (const auto& binding : std::initializer_list<std::pair<UINT, ID3D11ShaderResourceView*>>{
				 { 61, view(sky.texTrLut) },
				 { 62, view(sky.texSvLut) },
				 { 63, view(sky.texApLut) },
				 { 64, view(sky.texApShadow) },
				 { 66, view(sky.texSkyTail) },
				 { 67, view(sky.texVolCubeAux) },  // Cloud cubemap depth
				 { 109, view(sky.texLightningCubeLum) },
				 { 110, view(sky.texVolTr) },   // Main-view cloud, for the curtains' haze (ViewMedium::SampleViewMedium)
				 { 111, view(sky.texVolLum) },  //
				 { 113, view(sky.texLightningChannels) },
				 { 114, view(sky.texVolCubeTr) },
				 { 115, view(sky.texVolCubeLum) },
				 { 116, view(sky.texVolFilteredAux) } })  // Main-view cloud depth (ViewMedium's TexMediumCloudDepth)
			bindings[count++] = binding;
	}

	auto context = globals::d3d::context;
	for (size_t i = 0; i < count; ++i) {
		a_saved[i].first = bindings[i].first;
		context->PSGetShaderResources(bindings[i].first, 1, a_saved[i].second.put());
		context->PSSetShaderResources(bindings[i].first, 1, &bindings[i].second);
	}
	for (size_t i = count; i < a_saved.size(); ++i)
		a_saved[i] = { UINT_MAX, nullptr };
}

void RealRain::RestoreRainResources(RainResourceSlots& a_saved)
{
	auto context = globals::d3d::context;
	for (auto& [slot, saved] : a_saved) {
		if (slot == UINT_MAX)
			continue;
		ID3D11ShaderResourceView* restored = saved.get();
		context->PSSetShaderResources(slot, 1, &restored);
		slot = UINT_MAX;
		saved = nullptr;
	}
}

void RealRain::RestoreParticleResources()
{
	if (std::exchange(particleResourcesBound, false))
		RestoreRainResources(particleResources);
}

void RealRain::DrawRainCurtains(ID3D11ShaderResourceView* a_sceneDepth)
{
	// Valid again only once this frame's trace lands. Only last frame's trace is reused: the composite reprojects it with
	// last frame's camera, so a trace from before a gap in the curtains would land misaligned
	const uint32_t frame = globals::state->frameCount;
	bool historyValid = std::exchange(curtainHistoryValid, false) && curtainHistoryFrame + 1u == frame;
	auto context = globals::d3d::context;
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> renderTargets;
	std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targetViews{};
	winrt::com_ptr<ID3D11DepthStencilView> depthView;
	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targetViews.data(), depthView.put());
	for (size_t i = 0; i < targetViews.size(); ++i)
		renderTargets[i].attach(targetViews[i]);
	if (!targetViews[0] || !a_sceneDepth)
		return;

	// The traced texture follows the render target's size
	winrt::com_ptr<ID3D11Resource> targetResource;
	targetViews[0]->GetResource(targetResource.put());
	winrt::com_ptr<ID3D11Texture2D> targetTexture;
	if (!targetResource || FAILED(targetResource->QueryInterface(IID_PPV_ARGS(targetTexture.put()))))
		return;
	D3D11_TEXTURE2D_DESC targetDesc{};
	targetTexture->GetDesc(&targetDesc);
	const UINT width = (targetDesc.Width + kCurtainScale - 1) / kCurtainScale;
	const UINT height = (targetDesc.Height + kCurtainScale - 1) / kCurtainScale;
	if (!curtainTextures[0] || curtainTextures[0]->desc.Width != width || curtainTextures[0]->desc.Height != height) {
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;  // Coverage, coverage * distance, ray end, unused
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		try {
			for (auto& texture : curtainTextures) {
				texture = std::make_unique<Texture2D>(desc, "RealRain::Curtains");
				texture->CreateSRV(D3D11_SHADER_RESOURCE_VIEW_DESC{ .Format = desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
				texture->CreateRTV(D3D11_RENDER_TARGET_VIEW_DESC{ .Format = desc.Format, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } });
			}
		} catch (const std::exception& e) {
			logger::warn("[Real Rain] Failed to create the curtain textures, rain curtains skipped: {}", e.what());
			curtainTextures = {};
			return;
		}
		historyValid = false;
	}
	auto& traced = *curtainTextures[curtainCurrent];
	auto& history = *curtainTextures[curtainCurrent ^ 1u];
	// No history blend when it's stale or missing, or it would fade in as a ghost
	const float clear[4]{};
	if (!historyValid)
		context->ClearRenderTargetView(history.rtv.get(), clear);

	// Saves everything the curtains change, so the engine's cached state stays valid
	UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
	context->RSGetViewports(&viewportCount, viewports.data());
	winrt::com_ptr<ID3D11BlendState> blendState;
	float blendFactor[4]{};
	UINT sampleMask = 0;
	context->OMGetBlendState(blendState.put(), blendFactor, &sampleMask);
	std::array<ID3D11ShaderResourceView*, 2> pixelResources{};
	context->PSGetShaderResources(kLayerSceneDepthSlot, 2, pixelResources.data());
	winrt::com_ptr<ID3D11SamplerState> pixelSampler;
	context->PSGetSamplers(kCurtainSamplerSlot, 1, pixelSampler.put());

	globals::profiler->BeginPass("RealRain::Curtains");
	// Trace at quarter resolution with no depth test; the shader reads depth itself
	ID3D11RenderTargetView* tracedTarget = traced.rtv.get();
	context->OMSetRenderTargets(1, &tracedTarget, nullptr);
	const D3D11_VIEWPORT tracedViewport{ 0.0f, 0.0f, static_cast<float>(traced.desc.Width), static_cast<float>(traced.desc.Height), 0.0f, 1.0f };
	context->RSSetViewports(1, &tracedViewport);
	ID3D11ShaderResourceView* traceResources[2]{ a_sceneDepth, history.srv.get() };
	context->PSSetShaderResources(kLayerSceneDepthSlot, 2, traceResources);
	ID3D11SamplerState* sampler = curtainSampler.get();
	context->PSSetSamplers(kCurtainSamplerSlot, 1, &sampler);
	context->VSSetShader(curtainsVS.get(), nullptr, 0);
	context->PSSetShader(curtainsTracePS.get(), nullptr, 0);
	context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
	context->Draw(3, 0);

	// Composite over the scene at full resolution
	context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targetViews.data(), nullptr);
	context->RSSetViewports(viewportCount, viewports.data());
	ID3D11ShaderResourceView* compositeResources[2]{ a_sceneDepth, traced.srv.get() };
	context->PSSetShaderResources(kLayerSceneDepthSlot, 2, compositeResources);
	context->PSSetShader(curtainsCompositePS.get(), nullptr, 0);
	const float zeroFactor[4]{};
	context->OMSetBlendState(alphaBlendState.get(), zeroFactor, 0xFFFFFFFF);
	context->Draw(3, 0);
	globals::profiler->EndPass();
	curtainCurrent ^= 1u;
	curtainHistoryValid = true;
	curtainHistoryFrame = frame;

	// Unbind the traced texture before restoring the targets
	context->PSSetShaderResources(kLayerSceneDepthSlot, 2, pixelResources.data());
	for (auto* resource : pixelResources)
		if (resource)
			resource->Release();
	ID3D11SamplerState* restoredSampler = pixelSampler.get();
	context->PSSetSamplers(kCurtainSamplerSlot, 1, &restoredSampler);
	context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targetViews.data(), depthView.get());
	context->RSSetViewports(viewportCount, viewports.data());
	context->OMSetBlendState(blendState.get(), blendFactor, sampleMask);
}

void RealRain::DrawDropSkyTable()
{
	// Saves the targets, viewport and blend the table changes; the caller saves and restores the shaders
	auto context = globals::d3d::context;
	std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targetViews{};
	winrt::com_ptr<ID3D11DepthStencilView> depthView;
	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targetViews.data(), depthView.put());
	UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
	context->RSGetViewports(&viewportCount, viewports.data());
	winrt::com_ptr<ID3D11BlendState> blendState;
	float blendFactor[4]{};
	UINT sampleMask = 0;
	context->OMGetBlendState(blendState.put(), blendFactor, &sampleMask);

	globals::profiler->BeginPass("RealRain::DropSkyTable");
	// Unbound from the pixel stage first, so it's never bound as a view and a target at once
	ID3D11ShaderResourceView* noResource = nullptr;
	context->PSSetShaderResources(kSkyTableSlot, 1, &noResource);
	ID3D11RenderTargetView* tableTarget = skyTableTexture->rtv.get();
	context->OMSetRenderTargets(1, &tableTarget, nullptr);
	const D3D11_VIEWPORT tableViewport{ 0.0f, 0.0f, static_cast<float>(kSkyTableWidth), static_cast<float>(kSkyTableHeight), 0.0f, 1.0f };
	context->RSSetViewports(1, &tableViewport);
	context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
	context->VSSetShader(skyTableVS.get(), nullptr, 0);
	context->PSSetShader(skyTablePS.get(), nullptr, 0);
	context->Draw(3, 0);
	globals::profiler->EndPass();

	context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targetViews.data(), depthView.get());
	for (auto* view : targetViews)
		if (view)
			view->Release();
	context->RSSetViewports(viewportCount, viewports.data());
	context->OMSetBlendState(blendState.get(), blendFactor, sampleMask);
	ID3D11ShaderResourceView* table = skyTableTexture->srv.get();
	context->PSSetShaderResources(kSkyTableSlot, 1, &table);
}

bool RealRain::DrawShellFields(ID3D11RenderTargetView* a_target, ID3D11ShaderResourceView* a_sceneDepth)
{
	// The fields follow the render target's size
	winrt::com_ptr<ID3D11Resource> targetResource;
	a_target->GetResource(targetResource.put());
	winrt::com_ptr<ID3D11Texture2D> targetTexture;
	if (!targetResource || FAILED(targetResource->QueryInterface(IID_PPV_ARGS(targetTexture.put()))))
		return false;
	D3D11_TEXTURE2D_DESC targetDesc{};
	targetTexture->GetDesc(&targetDesc);
	const UINT width = (targetDesc.Width + kShellFieldScale - 1) / kShellFieldScale;
	const UINT height = (targetDesc.Height + kShellFieldScale - 1) / kShellFieldScale;
	if (!shellFieldTexture || shellFieldTexture->desc.Width != width || shellFieldTexture->desc.Height != height) {
		shellFieldTargets = {};
		shellFieldTexture = nullptr;
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = 1;
		desc.ArraySize = kShellFieldSlices;
		desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		try {
			shellFieldTexture = std::make_unique<Texture2D>(desc, "RealRain::ShellFields");
			shellFieldTexture->CreateSRV(D3D11_SHADER_RESOURCE_VIEW_DESC{ .Format = desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY, .Texture2DArray = { .MostDetailedMip = 0, .MipLevels = 1, .FirstArraySlice = 0, .ArraySize = kShellFieldSlices } });
			for (UINT slice = 0; slice < kShellFieldSlices; ++slice) {
				const D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{ .Format = desc.Format, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY, .Texture2DArray = { .MipSlice = 0, .FirstArraySlice = slice, .ArraySize = 1 } };
				DX::ThrowIfFailed(globals::d3d::device->CreateRenderTargetView(shellFieldTexture->resource.get(), &rtvDesc, shellFieldTargets[slice].put()));
				Util::SetResourceName(shellFieldTargets[slice].get(), "RealRain::ShellFields RTV");
			}
		} catch (const std::exception& e) {
			logger::warn("[Real Rain] Failed to create the shell field texture, rain shells skipped: {}", e.what());
			shellFieldTargets = {};
			shellFieldTexture = nullptr;
			return false;
		}
	}

	auto context = globals::d3d::context;
	UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
	context->RSGetViewports(&viewportCount, viewports.data());

	globals::profiler->BeginPass("RealRain::ShellFields");
	// Unbound from the pixel stage first, so it's never bound as a view and a target at once
	ID3D11ShaderResourceView* noResource = nullptr;
	context->PSSetShaderResources(kShellFieldSlot, 1, &noResource);
	std::array<ID3D11RenderTargetView*, kShellFieldSlices> fieldTargets{};
	for (UINT slice = 0; slice < kShellFieldSlices; ++slice)
		fieldTargets[slice] = shellFieldTargets[slice].get();
	context->OMSetRenderTargets(kShellFieldSlices, fieldTargets.data(), nullptr);
	// Bound only once no depth target is, so it's never bound as a view and a target at once
	context->PSSetShaderResources(kLayerSceneDepthSlot, 1, &a_sceneDepth);
	ID3D11SamplerState* sampler = curtainSampler.get();
	context->PSSetSamplers(kCurtainSamplerSlot, 1, &sampler);
	const D3D11_VIEWPORT fieldViewport{ 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f };
	context->RSSetViewports(1, &fieldViewport);
	context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
	context->VSSetShader(shellFieldsVS.get(), nullptr, 0);
	context->PSSetShader(shellFieldsPS.get(), nullptr, 0);
	context->Draw(3, 0);
	globals::profiler->EndPass();

	context->RSSetViewports(viewportCount, viewports.data());
	return true;
}

void RealRain::UpdateDriftTable(const PerFrame& a_data)
{
	const float since = std::max(a_data.MotionHistory.x, 1e-4f);  // Real s from now to the newest sample
	const float rate = std::max(a_data.MotionHistory.y, 1e-3f);
	const float count = a_data.MotionHistory.z;
	// Current drop motion relative to the camera, which predicts the drops ahead of now
	const float2 predicted{ a_data.DropVelocity.x + a_data.GustPush.z - a_data.CameraVelocity.x, a_data.DropVelocity.y + a_data.GustPush.w - a_data.CameraVelocity.y };
	// The drops' travel since tau real s ago, linear between the history samples
	const auto driftSince = [&](float a_tau) -> float2 {
		if (a_tau <= 0.0f)
			return predicted * a_tau;
		const float index = a_tau < since ? a_tau / since : 1.0f + (a_tau - since) * rate;
		if (index >= count)
			return motionHistoryUpload[static_cast<UINT>(count)];
		const UINT i = static_cast<UINT>(index);
		return float2::Lerp(motionHistoryUpload[i], motionHistoryUpload[i + 1], index - static_cast<float>(i));
	};
	// The table times hold every bend of the travel and of its averaged rate past the newest sample, so the shader's
	// linear lookup between them returns both exactly; before it, the shader takes the travel itself (DriftAt)
	const float step = 0.5f / rate;
	for (UINT j = 0; j < kDriftTableSize; ++j) {
		const float tau = j == 0 ? -kSlopeWindow : since - kSlopeWindow + static_cast<float>(j - 1) * step;
		const float2 path = driftSince(tau);
		const float2 slope = (driftSince(tau + kSlopeWindow) - driftSince(tau - kSlopeWindow)) / (2.0f * kSlopeWindow);
		driftTableUpload[j] = float4{ path.x, path.y, slope.x, slope.y };
	}
}

std::span<const float4> RealRain::BuildDriftTable()
{
	UpdateDriftTable(perFrameCache);
	return driftTableUpload;
}

bool RealRain::PrepareDriftTable()
{
	try {
		// Kept only once its view exists, so a failed creation is retried on a later frame
		if (!driftTableBuffer) {
			auto buffer = std::make_unique<StructuredBuffer>(StructuredBufferDesc<float4>(uint64_t{ kDriftTableSize }, false, true), kDriftTableSize, "RealRain::DriftTable");
			buffer->CreateSRV();
			driftTableBuffer = std::move(buffer);
		}
		UpdateDriftTable(perFrameCache);
		driftTableBuffer->Update(driftTableUpload.data(), sizeof(driftTableUpload));
		driftTableFailed = false;
		return true;
	} catch (const std::exception& e) {
		// Once per run of failures, not every frame
		if (!std::exchange(driftTableFailed, true))
			logger::warn("[Real Rain] Drift table upload failed, so the rain shells are skipped: {}", e.what());
		driftTableBuffer.reset();
		return false;
	}
}

void RealRain::DrawRainLayers()
{
	// The engine draws the rain volume once per frame
	const bool curtains = settings.Curtains && perFrameCache.Gust.w > 0.0f && perFrameCache.CurtainStrength > 0.0f;
	if ((!settings.Layers && !curtains) || !IsRefractiveRainPass() || !layersRasterizerState || !layersChecker.IsNewFrame())
		return;
	UpdateLayerShaders(settings.Layers, curtains);
	const bool skyTable = skyTableTexture && skyTableVS && skyTablePS;
	const bool drawCurtains = skyTable && curtains && curtainsVS && curtainsTracePS && curtainsCompositePS && curtainSampler;
	// The drift table is uploaded before any state changes, so a failure skips the shells without leaving the engine's
	// state half changed
	const bool drawShells = skyTable && settings.Layers && layersVS && layersPS && shellFieldsVS && shellFieldsPS && curtainSampler && PrepareDriftTable();
	if (!drawCurtains && !drawShells)
		return;

	auto context = globals::d3d::context;
	// Saves everything the shells change, so the engine's cached state stays valid
	winrt::com_ptr<ID3D11InputLayout> inputLayout;
	D3D11_PRIMITIVE_TOPOLOGY topology{};
	winrt::com_ptr<ID3D11VertexShader> vertexShader;
	winrt::com_ptr<ID3D11PixelShader> pixelShader;
	winrt::com_ptr<ID3D11RasterizerState> rasterizerState;
	winrt::com_ptr<ID3D11BlendState> blendState;
	float blendFactor[4]{};
	UINT sampleMask = 0;
	std::array<ID3D11Buffer*, 2> pixelBuffers{};
	winrt::com_ptr<ID3D11ShaderResourceView> pixelResource;
	winrt::com_ptr<ID3D11DepthStencilState> depthState;
	UINT stencilRef = 0;
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> renderTargets;
	winrt::com_ptr<ID3D11DepthStencilView> depthView;
	context->IAGetInputLayout(inputLayout.put());
	context->IAGetPrimitiveTopology(&topology);
	context->VSGetShader(vertexShader.put(), nullptr, nullptr);
	context->PSGetShader(pixelShader.put(), nullptr, nullptr);
	context->RSGetState(rasterizerState.put());
	context->OMGetBlendState(blendState.put(), blendFactor, &sampleMask);
	context->PSGetConstantBuffers(5, 2, pixelBuffers.data());
	context->PSGetShaderResources(kLayerSceneDepthSlot, 1, pixelResource.put());
	winrt::com_ptr<ID3D11ShaderResourceView> historyResource;
	context->PSGetShaderResources(kLayerHistorySlot, 1, historyResource.put());
	winrt::com_ptr<ID3D11ShaderResourceView> fieldResource;
	context->PSGetShaderResources(kShellFieldSlot, 1, fieldResource.put());
	winrt::com_ptr<ID3D11ShaderResourceView> zenithResource;
	context->PSGetShaderResources(kZenithDepthSlot, 1, zenithResource.put());
	winrt::com_ptr<ID3D11SamplerState> fieldSampler;
	context->PSGetSamplers(kCurtainSamplerSlot, 1, fieldSampler.put());
	context->OMGetDepthStencilState(depthState.put(), &stencilRef);
	std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targetViews{};
	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targetViews.data(), depthView.put());
	for (size_t i = 0; i < targetViews.size(); ++i)
		renderTargets[i].attach(targetViews[i]);

	// The shells read the depth they're tested against: the main depth, which includes water (the pre-water copy would
	// count drops down to the lake bed). A read-only view lets one draw test and read it; any other depth falls back to
	// the opaque scene's copy
	const auto& depthStencils = globals::game::renderer->GetDepthStencilData().depthStencils;
	const auto& mainDepth = depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	ID3D11DepthStencilView* readOnlyDepthView = nullptr;
	for (size_t i = 0; depthView && mainDepth.depthSRV && i < std::size(mainDepth.views); ++i)
		if (REX::W32::AsReal(mainDepth.views[i]) == depthView.get())
			readOnlyDepthView = REX::W32::AsReal(mainDepth.readOnlyViews[i]);
	ID3D11ShaderResourceView* sceneDepth = REX::W32::AsReal(readOnlyDepthView ? mainDepth.depthSRV : depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV);

	// Depth test without writes, or every later draw (the rain's own drops included) would fall behind the nearest shell
	D3D11_DEPTH_STENCIL_DESC depthDesc{};
	if (depthState) {
		depthState->GetDesc(&depthDesc);
	} else {
		depthDesc.DepthEnable = TRUE;
		depthDesc.DepthFunc = D3D11_COMPARISON_LESS;
	}
	depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
	depthDesc.StencilWriteMask = 0;  // A read-only depth view takes no writes of either kind
	if (!layersDepthState || std::memcmp(&depthDesc, &layersDepthDesc, sizeof(depthDesc)) != 0) {
		layersDepthState = nullptr;
		if (FAILED(globals::d3d::device->CreateDepthStencilState(&depthDesc, layersDepthState.put()))) {
			for (auto* buffer : pixelBuffers)
				if (buffer)
					buffer->Release();
			return;
		}
		Util::SetResourceName(layersDepthState.get(), "RealRain::LayersDepthState");
		layersDepthDesc = depthDesc;
	}

	ID3D11Buffer* featureBuffers[] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->PSSetConstantBuffers(5, 2, featureBuffers);
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->RSSetState(layersRasterizerState.get());
	RainResourceSlots rainResources;
	BindRainResources(rainResources);
	winrt::com_ptr<ID3D11ShaderResourceView> skyTableResource;
	context->PSGetShaderResources(kSkyTableSlot, 1, skyTableResource.put());
	DrawDropSkyTable();
	// Curtains first: they're behind the shells
	if (drawCurtains)
		DrawRainCurtains(sceneDepth);
	else
		curtainHistoryValid = false;
	if (drawShells && targetViews[0] && DrawShellFields(targetViews[0], sceneDepth)) {
		globals::profiler->BeginPass("RealRain::Layers");
		// The scene depth and the sampler stay bound from the fields. The depth view is read-only, or a different
		// resource from the depth copy the shells read, so binding it leaves that bound
		context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targetViews.data(), readOnlyDepthView ? readOnlyDepthView : depthView.get());
		ID3D11ShaderResourceView* fields = shellFieldTexture->srv.get();
		context->PSSetShaderResources(kShellFieldSlot, 1, &fields);
		ID3D11ShaderResourceView* history = driftTableBuffer->SRV();
		context->PSSetShaderResources(kLayerHistorySlot, 1, &history);
		// Skylighting's top-down capture tests cover past the precipitation occlusion map. Without Skylighting its
		// buffer's ZenithValid is 0, so the shells never read the slot
		const auto& skylighting = globals::features::skylighting;
		ID3D11ShaderResourceView* zenith = skylighting.loaded && skylighting.texZenithOcclusion ? skylighting.texZenithOcclusion->srv.get() : nullptr;
		context->PSSetShaderResources(kZenithDepthSlot, 1, &zenith);
		context->VSSetShader(layersVS.get(), nullptr, 0);
		context->PSSetShader(layersPS.get(), nullptr, 0);
		context->OMSetDepthStencilState(layersDepthState.get(), stencilRef);
		const float zeroFactor[4]{};
		context->OMSetBlendState(alphaBlendState.get(), zeroFactor, 0xFFFFFFFF);
		context->Draw(kLayerSegments * 6, 0);
		globals::profiler->EndPass();
	}

	RestoreRainResources(rainResources);
	ID3D11ShaderResourceView* restoredSkyTable = skyTableResource.get();
	context->PSSetShaderResources(kSkyTableSlot, 1, &restoredSkyTable);
	// Unbind the depth SRV before restoring the writable view, so it's never bound both ways
	ID3D11ShaderResourceView* restoredResource = pixelResource.get();
	context->PSSetShaderResources(kLayerSceneDepthSlot, 1, &restoredResource);
	ID3D11ShaderResourceView* restoredHistory = historyResource.get();
	context->PSSetShaderResources(kLayerHistorySlot, 1, &restoredHistory);
	ID3D11ShaderResourceView* restoredFields = fieldResource.get();
	context->PSSetShaderResources(kShellFieldSlot, 1, &restoredFields);
	ID3D11ShaderResourceView* restoredZenith = zenithResource.get();
	context->PSSetShaderResources(kZenithDepthSlot, 1, &restoredZenith);
	ID3D11SamplerState* restoredSampler = fieldSampler.get();
	context->PSSetSamplers(kCurtainSamplerSlot, 1, &restoredSampler);
	context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targetViews.data(), depthView.get());
	context->IASetInputLayout(inputLayout.get());
	context->IASetPrimitiveTopology(topology);
	context->VSSetShader(vertexShader.get(), nullptr, 0);
	context->PSSetShader(pixelShader.get(), nullptr, 0);
	context->RSSetState(rasterizerState.get());
	context->OMSetDepthStencilState(depthState.get(), stencilRef);
	context->OMSetBlendState(blendState.get(), blendFactor, sampleMask);
	context->PSSetConstantBuffers(5, 2, pixelBuffers.data());
	for (auto* buffer : pixelBuffers)
		if (buffer)
			buffer->Release();
}
