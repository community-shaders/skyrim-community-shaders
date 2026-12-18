#pragma once
#include "PaintLayers.h"
#include <wrl/client.h>

namespace SkinPaint::Masks
{
	using Microsoft::WRL::ComPtr;
	using SRV = ID3D11ShaderResourceView;
	struct Layer
	{
		ComPtr<SRV> tex;
		Pair value;
		float opacity;
		bool operator==(const Layer& b) const
		{
			return tex.Get() == b.tex.Get() && opacity == b.opacity && value.r == b.value.r && value.m == b.value.m;
		}
	};
	using Stack = std::vector<Layer>;
	struct TintCompositor
	{
		bool failed = false;
		ComPtr<ID3D11DeviceContext> record;
		ComPtr<ID3D11ComputeShader> shader;
		ComPtr<ID3D11Buffer> params;
		ComPtr<SRV> views[2];
		ComPtr<ID3D11UnorderedAccessView> outputs[2];
		int index = -1;
		UINT resolution = 0;
		Stack last;
		bool init(ID3D11Device* d, UINT side)
		{
			if (!record && FAILED(d->CreateDeferredContext(0, &record)))
				return false;
			if (!shader) {
				if (failed)
					return false;
				shader.Attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\Skin\\PaintMasksCS.hlsl", {}, "cs_5_0")));
				failed = !shader;
				if (failed)
					return false;
				Util::SetResourceName(shader.Get(), "Skin::PaintMasks");
			}
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = 32;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (!params && FAILED(d->CreateBuffer(&desc, nullptr, &params)))
				return false;
			Util::SetResourceName(params.Get(), "Skin::PaintLayer");
			if (resolution == side)
				return true;
			resolution = 0;
			D3D11_TEXTURE2D_DESC t{};
			t.Width = t.Height = side;
			t.MipLevels = t.ArraySize = t.SampleDesc.Count = 1;
			t.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			t.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			for (int i = 0; i < 2; i++) {
				ComPtr<ID3D11Texture2D> tex;
				if (FAILED(d->CreateTexture2D(&t, nullptr, &tex)) || FAILED(d->CreateShaderResourceView(tex.Get(), nullptr, views[i].ReleaseAndGetAddressOf())) || FAILED(d->CreateUnorderedAccessView(tex.Get(), nullptr, outputs[i].ReleaseAndGetAddressOf())))
					return false;
				Util::SetResourceName(tex.Get(), "Skin::PaintMask %d", i);
				Util::SetResourceName(views[i].Get(), "Skin::PaintMask %d SRV", i);
				Util::SetResourceName(outputs[i].Get(), "Skin::PaintMask %d UAV", i);
			}
			resolution = side;
			return true;
		}
		SRV* get(ID3D11Device* d, ID3D11DeviceContext* ctx, const Stack& layers)
		{
			if (layers.empty())
				return nullptr;
			if (index >= 0 && layers == last)
				return views[index].Get();
			UINT side = 512;
			for (auto& layer : layers) {
				ComPtr<ID3D11Resource> res;
				layer.tex->GetResource(&res);
				ComPtr<ID3D11Texture2D> tex;
				if (!res || FAILED(res.As(&tex)))
					return nullptr;
				D3D11_TEXTURE2D_DESC t{};
				tex->GetDesc(&t);
				side = std::max(side, std::min(2048u, std::max(t.Width, t.Height)));
			}
			index = -1;
			if (!init(d, side))
				return nullptr;
			record->CSSetShader(shader.Get(), nullptr, 0);
			record->CSSetConstantBuffers(0, 1, params.GetAddressOf());
			int next = 0;
			bool first = true;
			for (auto& layer : layers) {
				D3D11_SHADER_RESOURCE_VIEW_DESC v{};
				layer.tex->GetDesc(&v);
				struct Data
				{
					float r, m, a;
					UINT first, w, h, alpha, pad;
				} data{ layer.value.r / 100.f, layer.value.m / 100.f, layer.opacity, UINT(first), side, side, UINT(v.Format == DXGI_FORMAT_A8_UNORM), 0 };
				record->UpdateSubresource(params.Get(), 0, nullptr, &data, 0, 0);
				SRV* src[2] = { layer.tex.Get(), first ? nullptr : views[1 - next].Get() };
				record->CSSetShaderResources(0, 2, src);
				record->CSSetUnorderedAccessViews(0, 1, outputs[next].GetAddressOf(), nullptr);
				record->Dispatch((side + 7) / 8, (side + 7) / 8, 1);
				ID3D11UnorderedAccessView* none = nullptr;
				record->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
				SRV* blank[2]{};
				record->CSSetShaderResources(0, 2, blank);
				next = 1 - next;
				first = false;
			}
			ComPtr<ID3D11CommandList> commands;
			if (FAILED(record->FinishCommandList(FALSE, &commands)))
				return nullptr;
			Util::SetResourceName(commands.Get(), "Skin::ComposePaint");
			ctx->ExecuteCommandList(commands.Get(), TRUE);
			last = layers;
			index = 1 - next;
			return views[index].Get();
		}
	};
}
