#include "PaintMasks.h"
#include "Buffer.h"
#include "Globals.h"
#include "Utils/AsyncShaderSet.h"

namespace SkinPaint::Masks
{
	namespace
	{
		Util::AsyncShaderSet programs;
		winrt::com_ptr<ID3D11ComputeShader> shader;
		winrt::com_ptr<ID3D11DeviceContext> record;
		eastl::unique_ptr<ConstantBuffer> params;
		eastl::unique_ptr<Texture2D> targets[2];
		int index = -1;
		Stack last;

		void Allocate(UINT side, bool pingPong)
		{
			if (!record) {
				DX::ThrowIfFailed(globals::d3d::device->CreateDeferredContext(0, record.put()));
				Util::SetResourceName(record.get(), "Skin::PaintContext");
			}
			if (!params)
				params = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc(32u, false), "Skin::PaintLayer");
			// Keep fractional coverage through successive blends. One tint needs only one target.
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = desc.Height = side;
			desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			for (int i = 0; i < 2; ++i) {
				if (i && !pingPong) {
					targets[i].reset();
					break;
				}
				if (targets[i] && targets[i]->desc.Width == side)
					continue;
				targets[i].reset();
				auto texture = eastl::make_unique<Texture2D>(desc, i ? "Skin::PaintMask1" : "Skin::PaintMask0");
				D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = desc.Format;
				srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srv.Texture2D.MipLevels = 1;
				texture->CreateSRV(srv);
				D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
				uav.Format = desc.Format;
				uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				texture->CreateUAV(uav);
				targets[i] = std::move(texture);
			}
		}

		SRV* Dispatch(const Stack& layers)
		{
			UINT side = 512;
			for (auto& layer : layers) {
				winrt::com_ptr<ID3D11Resource> res;
				layer.tex->GetResource(res.put());
				winrt::com_ptr<ID3D11Texture2D> tex;
				if (!res || !(tex = res.try_as<ID3D11Texture2D>()))
					return nullptr;
				D3D11_TEXTURE2D_DESC t{};
				tex->GetDesc(&t);
				side = std::max(side, std::min(2048u, std::max(t.Width, t.Height)));
			}
			index = -1;
			Allocate(side, layers.size() > 1);
			record->CSSetShader(shader.get(), nullptr, 0);
			auto* buffer = params->CB();
			record->CSSetConstantBuffers(0, 1, &buffer);
			int next = 0;
			bool first = true;
			for (auto& layer : layers) {
				D3D11_SHADER_RESOURCE_VIEW_DESC v{};
				layer.tex->GetDesc(&v);
				struct Data
				{
					float r, m, a;
					UINT first, w, h, alpha, pad;
					UINT reserved[8];
				} data{ layer.value.roughness / 100.f, layer.value.metallic / 100.f, layer.opacity, UINT(first), side, side, UINT(v.Format == DXGI_FORMAT_A8_UNORM), 0 };
				static_assert(sizeof(Data) == GetCBufferSize(32));
				record->UpdateSubresource(buffer, 0, nullptr, &data, 0, 0);
				SRV* src[2] = { layer.tex.get(), first ? nullptr : targets[1 - next]->srv.get() };
				record->CSSetShaderResources(0, 2, src);
				auto* output = targets[next]->uav.get();
				record->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				record->Dispatch((side + 7) / 8, (side + 7) / 8, 1);
				ID3D11UnorderedAccessView* none = nullptr;
				record->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
				SRV* blank[2]{};
				record->CSSetShaderResources(0, 2, blank);
				next = 1 - next;
				first = false;
			}
			winrt::com_ptr<ID3D11CommandList> commands;
			if (FAILED(record->FinishCommandList(FALSE, commands.put())))
				return nullptr;
			Util::SetResourceName(commands.get(), "Skin::ComposePaint");
			globals::d3d::context->ExecuteCommandList(commands.get(), TRUE);
			last = layers;
			index = 1 - next;
			return targets[index]->srv.get();
		}
	}

	void Release()
	{
		index = -1;
		last.clear();
		for (auto& target : targets)
			target.reset();
		record = nullptr;
		params.reset();
	}

	void Reload()
	{
		Release();
		programs.Cancel();
		programs.Add(shader, L"Data\\Shaders\\Skin\\PaintMasksCS.hlsl");
	}

	bool PublishShader()
	{
		if (!programs.Pending())
			return false;
		programs.Publish();
		if (!shader)
			return false;
		Util::SetResourceName(shader.get(), "Skin::PaintMasks");
		return true;
	}

	SRV* Compose(const Stack& layers)
	{
		if (layers.empty()) {
			Release();
			return nullptr;
		}
		if (!shader)
			return nullptr;
		if (index >= 0 && layers == last)
			return targets[index]->srv.get();
		try {
			return Dispatch(layers);
		} catch (const std::exception& error) {
			logger::warn("[Advanced Skin] Could not create paint mask: {}", error.what());
			// Keep the compiled shader. The next refreshed snapshot can retry allocation.
			Release();
			return nullptr;
		}
	}
}
