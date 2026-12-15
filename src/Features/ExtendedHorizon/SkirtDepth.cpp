// Adapted from hakasapl/HorizonFix, SkirtDepth.cpp (GPL-3.0 with Modding Exception).
#include "Features/ExtendedHorizon.h"

#include "Globals.h"
#include "RenderGraph/Engine/Engine.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/D3D.h"

namespace
{
	using Microsoft::WRL::ComPtr;

	// Match ExtendedHorizon::FoldedDepth in Common/ExtendedHorizon.hlsli. The narrowed viewport pulls
	// distant fragments forward by eight D24 steps. Cancel that and leave a small margin
	// behind coplanar water without changing the distance used for fog appreciably.
	constexpr int kDepthSteps = 8;
	constexpr float kBackdropDepth = 1.0f - kDepthSteps / 16777216.0f;
	RE::BSFixedString tileName;

	// VanillaBinding supplies FeatureData to PS and CS. The water VS also needs it to
	// choose between normal clipping and folding, even when this world has no skirt.
	ComPtr<ID3D11Buffer> savedFeatureBuffer;
	bool bufferBound = false;

	struct SetupTechnique
	{
		static bool thunk(RE::BSShader* shader, uint32_t technique)
		{
			const bool ok = func(shader, technique);
			if (ok && globals::state->customVertexShader && !bufferBound) {
				auto context = globals::d3d::context;
				context->VSGetConstantBuffers(6, 1, savedFeatureBuffer.GetAddressOf());
				auto* buffer = globals::state->featureDataCB->CB();
				context->VSSetConstantBuffers(6, 1, &buffer);
				bufferBound = true;
			}
			return ok;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RestoreTechnique
	{
		static void thunk(RE::BSShader* shader, uint32_t technique)
		{
			if (std::exchange(bufferBound, false)) {
				globals::d3d::context->VSSetConstantBuffers(6, 1, savedFeatureBuffer.GetAddressOf());
				savedFeatureBuffer.Reset();
			}
			func(shader, technique);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	ID3D11RasterizerState* GetSkirtState(ID3D11RasterizerState* source)
	{
		struct Entry
		{
			ComPtr<ID3D11RasterizerState> original;
			ComPtr<ID3D11RasterizerState> biased;
		};
		static std::array<Entry, 8> cache;
		static size_t next = 0;
		for (auto& entry : cache)
			if (entry.biased && entry.original.Get() == source)
				return entry.biased.Get();

		CD3D11_RASTERIZER_DESC desc(D3D11_DEFAULT);
		if (source)
			source->GetDesc(&desc);
		desc.DepthClipEnable = FALSE;
		desc.DepthBias = kDepthSteps + 4;
		desc.DepthBiasClamp = 0.0f;
		desc.SlopeScaledDepthBias = 1.0f;
		ComPtr<ID3D11RasterizerState> state;
		if (FAILED(globals::d3d::device->CreateRasterizerState(&desc, state.GetAddressOf())))
			return nullptr;
		Util::SetResourceName(state.Get(), "ExtendedHorizon::SkirtDepth");
		auto& entry = cache[next++ % cache.size()];
		entry.original = source;
		entry.biased = std::move(state);
		return entry.biased.Get();
	}

	// Water draws on the immediate context. Each geometry setup is paired with a restore.
	struct DepthState
	{
		ComPtr<ID3D11RasterizerState> saved;
		ID3D11RasterizerState* bound = nullptr;
		std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
		UINT count = 0;
		D3D11_VIEWPORT adjusted{};
	} depth;

	struct SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t flags)
		{
			func(shader, pass, flags);
			if (!pass || !pass->geometry || pass->geometry->name != tileName)
				return;

			const auto context = globals::d3d::context;
			depth.count = static_cast<UINT>(depth.viewports.size());
			context->RSGetViewports(&depth.count, depth.viewports.data());
			if (!depth.count)
				return;
			context->RSGetState(depth.saved.ReleaseAndGetAddressOf());
			depth.bound = GetSkirtState(depth.saved.Get());
			if (!depth.bound) {
				depth.saved.Reset();
				return;
			}
			depth.adjusted = depth.viewports.front();
			depth.adjusted.MaxDepth = kBackdropDepth;
			context->RSSetState(depth.bound);
			context->RSSetViewports(1, &depth.adjusted);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RestoreGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t flags)
		{
			if (depth.bound) {
				// Don't overwrite state rebound by another water hook during this draw.
				const auto context = globals::d3d::context;
				UINT count = 1;
				D3D11_VIEWPORT current{};
				context->RSGetViewports(&count, &current);
				if (count == 1 && current == depth.adjusted)
					context->RSSetViewports(depth.count, depth.viewports.data());
				ComPtr<ID3D11RasterizerState> state;
				context->RSGetState(state.GetAddressOf());
				if (state.Get() == depth.bound)
					context->RSSetState(depth.saved.Get());
				depth.saved.Reset();
				depth.bound = nullptr;
			}
			func(shader, pass, flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void ExtendedHorizon::PostPostLoad()
{
	Snapshot::RegisterCapture(&ExtendedHorizon::Capture);
	// In graph mode Drawcall Limit Fix draws the skirt, and Water.hlsl applies its depth state (DCLFSkirtDepth).
	if (RenderGraph::Engine::GraphMode())
		return;
	tileName = kTileName;
	stl::write_vfunc<0x2, SetupTechnique>(RE::VTABLE_BSWaterShader[0]);
	stl::write_vfunc<0x3, RestoreTechnique>(RE::VTABLE_BSWaterShader[0]);
	stl::write_vfunc<0x6, SetupGeometry>(RE::VTABLE_BSWaterShader[0]);
	stl::write_vfunc<0x7, RestoreGeometry>(RE::VTABLE_BSWaterShader[0]);
}
