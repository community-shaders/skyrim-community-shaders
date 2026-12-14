#include "TerrainVTCompress.h"

#include <chrono>

#include "State.h"
#include "Util.h"

void TerrainVTCompress::StartCompile()
{
	shader = std::async(std::launch::async, []() {
		return Util::CompileShader(L"Data\\Shaders\\ExtendedMaterials\\TerrainVTCompress.cs.hlsl", {}, "cs_5_0");
	}).share();
}

void TerrainVTCompress::SetupResources()
{
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = kBlocks;
	desc.Height = kBlocks;
	desc.MipLevels = 1;
	desc.ArraySize = kSlices;
	desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;

	try {
		blocks = std::make_unique<Texture2D>(desc, "ExtendedMaterials::TerrainVTCompress Blocks");
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = desc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uavDesc.Texture2DArray.ArraySize = kSlices;
		blocks->CreateUAV(uavDesc);
	} catch (...) {
		logger::error("[Extended Materials] Terrain VT block texture creation failed; compression is off");
		blocks.reset();
		return;
	}
	StartCompile();
}

void TerrainVTCompress::ClearShaderCache()
{
	if (shader.valid()) {
		if (auto* compiled = shader.get())
			compiled->Release();
		shader = {};
	}
	if (blocks)
		StartCompile();
}

bool TerrainVTCompress::Ready() const
{
	if (!blocks || !shader.valid() || shader.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		return false;
	return shader.get() != nullptr;
}

bool TerrainVTCompress::Failed() const
{
	if (!blocks)
		return true;
	return shader.valid() && shader.wait_for(std::chrono::seconds(0)) == std::future_status::ready && shader.get() == nullptr;
}

bool TerrainVTCompress::Compress(ID3D11ShaderResourceView* scratch, ID3D11Texture2D* pool, uint32_t tileX, uint32_t tileY)
{
	if (!Ready() || !scratch || !pool)
		return false;

	auto* context = globals::d3d::context;
	winrt::com_ptr<ID3D11ComputeShader> oldShader;
	context->CSGetShader(oldShader.put(), nullptr, nullptr);
	winrt::com_ptr<ID3D11ShaderResourceView> oldSRV;
	context->CSGetShaderResources(0, 1, oldSRV.put());
	ID3D11UnorderedAccessView* oldUAV = nullptr;
	context->CSGetUnorderedAccessViews(0, 1, &oldUAV);

	ID3D11UnorderedAccessView* uav = blocks->uav.get();
	context->CSSetShader(static_cast<ID3D11ComputeShader*>(shader.get()), nullptr, 0);
	context->CSSetShaderResources(0, 1, &scratch);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->Dispatch((kBlocks + 7) / 8, (kBlocks + 7) / 8, kSlices);

	// Unbind first: the blocks cannot be a copy source while bound as a UAV.
	ID3D11ShaderResourceView* noSRV = nullptr;
	ID3D11UnorderedAccessView* noUAV = nullptr;
	context->CSSetShaderResources(0, 1, &noSRV);
	context->CSSetUnorderedAccessViews(0, 1, &noUAV, nullptr);

	D3D11_TEXTURE2D_DESC poolDesc;
	pool->GetDesc(&poolDesc);
	const D3D11_BOX box{ 0, 0, 0, kBlocks, kBlocks, 1 };
	for (uint32_t slice = 0; slice < kSlices; ++slice) {
		// A block texel lands on the 4 x 4 texels it encodes, so the destination is in texels.
		context->CopySubresourceRegion(pool, D3D11CalcSubresource(0, slice, poolDesc.MipLevels), tileX * kTileTexels, tileY * kTileTexels, 0,
			blocks->resource.get(), D3D11CalcSubresource(0, slice, 1), &box);
	}

	ID3D11ShaderResourceView* restoreSRV = oldSRV.get();
	context->CSSetShader(oldShader.get(), nullptr, 0);
	context->CSSetShaderResources(0, 1, &restoreSRV);
	context->CSSetUnorderedAccessViews(0, 1, &oldUAV, nullptr);
	if (oldUAV)
		oldUAV->Release();
	return true;
}
