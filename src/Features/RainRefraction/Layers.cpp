#include "Features/RainRefraction.h"

#include "Features/ExponentialHeightFog.h"
#include "Features/PhysicalSky.h"
#include "State.h"
#include "Utils/D3D.h"

// Rain shells, kept apart from RainRefraction.cpp: PhysicalSky.h and the Effects 11 headers both declare a TextureManager

void RainRefraction::ClearShaderCache()
{
	layersVS = nullptr;
	layersPS = nullptr;
	layerShadersRequested = false;
}

void RainRefraction::EnsureLayerShaders()
{
	if (layerShadersRequested)
		return;
	layerShadersRequested = true;

	std::vector<std::pair<const char*, const char*>> defines;
	if (globals::features::physicalSky.loaded)
		defines.emplace_back("PHYSICAL_SKY", "");
	if (globals::features::exponentialHeightFog.loaded)
		defines.emplace_back("EXP_HEIGHT_FOG", "");
	layersVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\RainRefraction\\Layers.hlsl", defines, "vs_5_0")));
	layersPS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\RainRefraction\\Layers.hlsl", defines, "ps_5_0")));
	if (!layersVS || !layersPS) {
		logger::warn("[Rain Refraction] Rain shell shaders failed to compile, rain shells disabled");
		layersVS = nullptr;
		layersPS = nullptr;
		return;
	}
	Util::SetResourceName(layersVS.get(), "RainRefraction::LayersVS");
	Util::SetResourceName(layersPS.get(), "RainRefraction::LayersPS");
}

void RainRefraction::DrawRainLayers()
{
	// The engine draws the rain volume once per frame
	if (!settings.Layers || !IsRefractiveRainPass() || !layersRasterizerState || !layersChecker.IsNewFrame())
		return;
	EnsureLayerShaders();
	if (!layersVS || !layersPS)
		return;

	auto context = globals::d3d::context;
	// Everything the shells change, so the engine's cached state stays true once they are drawn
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
	context->IAGetInputLayout(inputLayout.put());
	context->IAGetPrimitiveTopology(&topology);
	context->VSGetShader(vertexShader.put(), nullptr, nullptr);
	context->PSGetShader(pixelShader.put(), nullptr, nullptr);
	context->RSGetState(rasterizerState.put());
	context->OMGetBlendState(blendState.put(), blendFactor, &sampleMask);
	context->PSGetConstantBuffers(5, 2, pixelBuffers.data());
	context->PSGetShaderResources(kLayerSceneDepthSlot, 1, pixelResource.put());
	context->OMGetDepthStencilState(depthState.put(), &stencilRef);

	// The shells are transparent: they keep the rain's depth test but never write depth, or every later draw this
	// frame, the rain's own drops included, would fall behind the nearest shell
	D3D11_DEPTH_STENCIL_DESC depthDesc{};
	if (depthState) {
		depthState->GetDesc(&depthDesc);
	} else {
		depthDesc.DepthEnable = TRUE;
		depthDesc.DepthFunc = D3D11_COMPARISON_LESS;
	}
	depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
	if (!layersDepthState || std::memcmp(&depthDesc, &layersDepthDesc, sizeof(depthDesc)) != 0) {
		layersDepthState = nullptr;
		if (FAILED(globals::d3d::device->CreateDepthStencilState(&depthDesc, layersDepthState.put()))) {
			for (auto* buffer : pixelBuffers)
				if (buffer)
					buffer->Release();
			return;
		}
		Util::SetResourceName(layersDepthState.get(), "RainRefraction::LayersDepthState");
		layersDepthDesc = depthDesc;
	}

	globals::profiler->BeginPass("RainRefraction::Layers");
	ID3D11Buffer* featureBuffers[] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->PSSetConstantBuffers(5, 2, featureBuffers);
	// The opaque scene's depth, so each shell keeps only the drops in front of it
	ID3D11ShaderResourceView* sceneDepth = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV;
	context->PSSetShaderResources(kLayerSceneDepthSlot, 1, &sceneDepth);
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(layersVS.get(), nullptr, 0);
	context->PSSetShader(layersPS.get(), nullptr, 0);
	context->RSSetState(layersRasterizerState.get());
	context->OMSetDepthStencilState(layersDepthState.get(), stencilRef);
	const float zeroFactor[4]{};
	context->OMSetBlendState(alphaBlendState.get(), zeroFactor, 0xFFFFFFFF);
	context->DrawInstanced(kLayerSegments * 6, kLayerShellCount, 0, 0);
	globals::profiler->EndPass();

	context->IASetInputLayout(inputLayout.get());
	context->IASetPrimitiveTopology(topology);
	context->VSSetShader(vertexShader.get(), nullptr, 0);
	context->PSSetShader(pixelShader.get(), nullptr, 0);
	context->RSSetState(rasterizerState.get());
	context->OMSetDepthStencilState(depthState.get(), stencilRef);
	context->OMSetBlendState(blendState.get(), blendFactor, sampleMask);
	context->PSSetConstantBuffers(5, 2, pixelBuffers.data());
	ID3D11ShaderResourceView* restoredResource = pixelResource.get();
	context->PSSetShaderResources(kLayerSceneDepthSlot, 1, &restoredResource);
	for (auto* buffer : pixelBuffers)
		if (buffer)
			buffer->Release();
}
