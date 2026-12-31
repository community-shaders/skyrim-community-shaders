#include "VanillaBinding.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/PhysicalSky.h"
#include "Features/RTGI.h"
#include "Features/TerrainShadows.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

namespace VanillaBinding
{
	void BindSharedConstantBuffers(SharedBuffers a_buffers)
	{
		auto* state = globals::state;
		auto* context = globals::d3d::context;
		ID3D11Buffer* buffers[] = { state->permutationCB->CB(), state->sharedDataCB->CB(), state->featureDataCB->CB() };
		if (a_buffers == SharedBuffers::All)
			context->PSSetConstantBuffers(4, static_cast<UINT>(std::size(buffers)), buffers);
		else
			context->PSSetConstantBuffers(5, 2, buffers + 1);
		context->CSSetConstantBuffers(5, 2, buffers + 1);
	}

	void BindSceneDepth()
	{
		auto* srv = Util::GetCurrentSceneDepthSRV(true);
		globals::d3d::context->PSSetShaderResources(17, 1, &srv);
	}

	void BindSkyResources(const RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->shaderProperty)
			return;

		auto* state = globals::state;
		auto* context = globals::d3d::context;
		// The Sky vertex shader uses the per-draw Sun, Moon and Secunda flags for billboard sizing.
		auto* permutationBuffer = state->permutationCB->CB();
		context->VSSetConstantBuffers(4, 1, &permutationBuffer);

		const auto* skyProperty = static_cast<const RE::BSSkyShaderProperty*>(a_pass->shaderProperty);
		if (skyProperty->uiSkyObjectType != RE::BSSkyShaderProperty::SkyObject::SO_SUN_GLARE)
			return;

		auto* sharedBuffer = state->sharedDataCB->CB();
		context->VSSetConstantBuffers(5, 1, &sharedBuffer);
		// The glare's DSV is kMAIN in third person and the z-prepass copy in first person; D3D nulls an SRV of the bound DSV, so read the other
		const bool mainIsTarget = globals::game::shadowState->GetRuntimeData().depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
		auto* depthSRV = REX::W32::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[mainIsTarget ? RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY : RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
		context->VSSetShaderResources(17, 1, &depthSRV);
	}

	void BindGrassResources()
	{
		auto* state = globals::state;
		auto* context = globals::d3d::context;

		ID3D11Buffer* buffers[] = { state->permutationCB->CB(), state->sharedDataCB->CB(), state->featureDataCB->CB() };
		context->VSSetConstantBuffers(4, static_cast<UINT>(std::size(buffers)), buffers);

		BindGrassLighting(false);
	}

	void BindGrassLighting(bool a_compute)
	{
		auto* context = globals::d3d::context;
		const auto setShaderResources = a_compute ? &ID3D11DeviceContext::CSSetShaderResources : &ID3D11DeviceContext::VSSetShaderResources;
		const auto setSamplers = a_compute ? &ID3D11DeviceContext::CSSetSamplers : &ID3D11DeviceContext::VSSetSamplers;

		const auto bind = [&](UINT a_slot, const auto& a_texture) {
			ID3D11ShaderResourceView* srv = a_texture ? a_texture->srv.get() : nullptr;
			(context->*setShaderResources)(a_slot, 1, &srv);
		};

		auto& cloudShadows = globals::features::cloudShadows;
		auto& physicalSky = globals::features::physicalSky;
		auto& terrainShadows = globals::features::terrainShadows;

		(context->*setSamplers)(0, 1, &globals::deferred->linearSampler);

		// Matches CloudShadows::BindOcclusion, so grass drops stale clouds with everything else.
		bind(25, cloudShadows.captureWindow.IsCurrent(globals::state->frameCount) ? cloudShadows.texCubemapCloudOccCopy : nullptr);
		bind(54, physicalSky.texDirLightTr);
		bind(60, terrainShadows.texShadowHeight);
		bind(69, physicalSky.texCloudShadowMean);
		bind(112, physicalSky.texShadowVolume);
	}

	/** Sets what water draws write, which differs from the game's blend state. The game's mask pass only writes the mask in the third
	 * channel, but Water.hlsl also stores the normal of the surface there, and later passes only read the third and fourth
	 * channel. The lit water has a second target for the composite of its reflection, which other water must not write. */
	enum class WaterOutput
	{
		kReflection,
		kColor,
		kMask
	};
	static void SetWaterOutput(WaterOutput a_output)
	{
		static winrt::com_ptr<ID3D11BlendState> states[3][2];
		auto& [usual, changed] = states[static_cast<size_t>(a_output)];
		auto* context = globals::d3d::context;
		winrt::com_ptr<ID3D11BlendState> current;
		float factor[4];
		UINT samples;
		context->OMGetBlendState(current.put(), factor, &samples);
		if (!current || current == changed)
			return;
		if (current != usual) {
			D3D11_BLEND_DESC desc;
			current->GetDesc(&desc);
			if (!desc.IndependentBlendEnable)
				std::fill(std::begin(desc.RenderTarget) + 1, std::end(desc.RenderTarget), desc.RenderTarget[0]);
			desc.IndependentBlendEnable = true;
			if (a_output == WaterOutput::kMask) {
				desc.RenderTarget[0].RenderTargetWriteMask |= D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN;
			} else {
				desc.RenderTarget[1].BlendEnable = false;
				desc.RenderTarget[1].RenderTargetWriteMask = a_output == WaterOutput::kReflection ? D3D11_COLOR_WRITE_ENABLE_ALL : 0;
			}
			changed = nullptr;
			if (FAILED(globals::d3d::device->CreateBlendState(&desc, changed.put())))
				return;
			Util::SetResourceName(changed.get(), "VanillaBinding::WaterOutput");
			usual = current;
		}
		context->OMSetBlendState(changed.get(), factor, samples);
		// Makes the game set its own again for the next draw
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
	}

	void BindDrawResources()
	{
		if (!globals::shaderCache->IsEnabled())
			return;

		const auto* state = globals::state;
		const auto* shader = state->currentShader;
		if (!state->customPixelShader || !shader)
			return;

		if (shader->shaderType.get() == RE::BSShader::Type::Water) {
			if ((state->currentPixelDescriptor >> 11 & 0xF) == static_cast<uint32_t>(SIE::ShaderCache::WaterShaderTechniques::Stencil)) {
				SetWaterOutput(WaterOutput::kMask);
			} else if (globals::deferred->DefersWaterReflection(state->currentPixelDescriptor)) {
				globals::deferred->BindWaterReflection();
				SetWaterOutput(WaterOutput::kReflection);
			} else {
				ID3D11RenderTargetView* targets[2]{};
				globals::d3d::context->OMGetRenderTargets(2, targets, nullptr);
				if (targets[1])
					SetWaterOutput(WaterOutput::kColor);
				for (auto* target : targets)
					if (target)
						target->Release();
			}
			return;
		}

		if (shader->shaderType.get() != RE::BSShader::Type::ImageSpace)
			return;

		const std::string_view name = static_cast<const RE::BSImagespaceShader*>(shader)->name;
		// Blends the finished water into the scene
		if (name == "BSImagespaceShaderISWaterBlend")
			globals::deferred->CompositeWater(RE::RENDER_TARGETS::kRAW_WATER);
		if (name == "BSImagespaceShaderReflectionsRayTracing") {
			// The water mask at full size instead of the game's half size copy, which blends the normals at the edges of water
			auto* mask = REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[2]].SRV);
			globals::d3d::context->PSSetShaderResources(0, 1, &mask);
			auto* reflections = REX::W32::AsReal(globals::game::renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].SRV);
			globals::d3d::context->PSSetShaderResources(4, 1, &reflections);
			globals::game::shadowState->GetRuntimeData().PSResourceModifiedBits |= (1u << 0) | (1u << 4);
			// The pass's inputs are bound now, and the traced reflections of water need them too
			if (globals::features::rtgi.loaded)
				globals::features::rtgi.ReflectInWater();
		}
	}
}
