#include "TerrainVT.h"
#include "LodTerrain.h"
#include "ORGTerrainVT.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>

#include "State.h"
#include "Util.h"

namespace
{
	constexpr uint32_t kTileCount = TerrainVT::kTilesX * TerrainVT::kTilesY;
	constexpr uint32_t kTableEntries = TerrainVT::kTableSize * TerrainVT::kTableSize;
}

uint64_t TerrainVT::Key(uint32_t mip, int32_t x, int32_t y)
{
	return (static_cast<uint64_t>(mip) << 56) | (static_cast<uint64_t>(static_cast<uint32_t>(x) & 0xFFFFFFFu) << 28) | (static_cast<uint32_t>(y) & 0xFFFFFFFu);
}

uint32_t TerrainVT::Entry(const Page& page)
{
	return (page.tileX & 0xFFu) | ((page.tileY & 0xFFu) << 8) |
	       ((static_cast<uint32_t>(page.x >> 6) & 0x7Fu) << 16) | ((static_cast<uint32_t>(page.y >> 6) & 0x7Fu) << 23) | 0x80000000u;
}

uint32_t* TerrainVT::TableEntry(const Page& page)
{
	return &cpuTable[page.mip * kTableEntries + (static_cast<uint32_t>(page.y) & (kTableSize - 1)) * kTableSize + (static_cast<uint32_t>(page.x) & (kTableSize - 1))];
}

void TerrainVT::SetupResources()
{
	auto* device = globals::d3d::device;
	try {
		D3D11_TEXTURE2D_DESC tableDesc{};
		tableDesc.Width = kTableSize;
		tableDesc.Height = kTableSize;
		tableDesc.MipLevels = 1;
		tableDesc.ArraySize = kMips;
		tableDesc.Format = DXGI_FORMAT_R32_UINT;
		tableDesc.SampleDesc.Count = 1;
		tableDesc.Usage = D3D11_USAGE_DEFAULT;
		tableDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		pageTable = std::make_unique<Texture2D>(tableDesc, "ExtendedMaterials::TerrainVT PageTable");
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = tableDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		srvDesc.Texture2DArray.MipLevels = 1;
		srvDesc.Texture2DArray.ArraySize = kMips;
		pageTable->CreateSRV(srvDesc);

		D3D11_TEXTURE2D_DESC poolDesc{};
		poolDesc.Width = kTilesX * kTileTexels;
		poolDesc.Height = kTilesY * kTileTexels;
		poolDesc.MipLevels = 1;
		poolDesc.ArraySize = kSlices;
		poolDesc.Format = DXGI_FORMAT_BC3_UNORM;
		poolDesc.SampleDesc.Count = 1;
		poolDesc.Usage = D3D11_USAGE_DEFAULT;
		poolDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		pool = std::make_unique<Texture2D>(poolDesc, "ExtendedMaterials::TerrainVT Pool");
		srvDesc.Format = poolDesc.Format;
		srvDesc.Texture2DArray.ArraySize = kSlices;
		pool->CreateSRV(srvDesc);

		D3D11_TEXTURE2D_DESC scratchDesc{};
		scratchDesc.Width = kTileTexels;
		scratchDesc.Height = kTileTexels;
		scratchDesc.MipLevels = 1;
		scratchDesc.ArraySize = kSlices;
		scratchDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scratchDesc.SampleDesc.Count = 1;
		scratchDesc.Usage = D3D11_USAGE_DEFAULT;
		scratchDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		scratch = std::make_unique<Texture2D>(scratchDesc, "ExtendedMaterials::TerrainVT Scratch");
		srvDesc.Format = scratchDesc.Format;
		scratch->CreateSRV(srvDesc);
		for (uint32_t slice = 0; slice < kSlices; ++slice) {
			D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
			rtvDesc.Format = scratchDesc.Format;
			rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			rtvDesc.Texture2DArray.FirstArraySlice = slice;
			rtvDesc.Texture2DArray.ArraySize = 1;
			DX::ThrowIfFailed(device->CreateRenderTargetView(scratch->resource.get(), &rtvDesc, scratchRTV[slice].put()));
			Util::SetResourceName(scratchRTV[slice].get(), "ExtendedMaterials::TerrainVT Scratch RTV %u", slice);
		}

		D3D11_BUFFER_DESC requestDesc{};
		requestDesc.ByteWidth = kRequestUints * sizeof(uint32_t);
		requestDesc.Usage = D3D11_USAGE_DEFAULT;
		requestDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		requestDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		requestBuffer = std::make_unique<Buffer>(requestDesc, nullptr, "ExtendedMaterials::TerrainVT Requests");
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = kRequestUints;
		uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		requestBuffer->CreateUAV(uavDesc);

		D3D11_BUFFER_DESC stagingDesc{};
		stagingDesc.ByteWidth = requestDesc.ByteWidth;
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		for (uint32_t i = 0; i < 3; ++i) {
			const std::string name = "ExtendedMaterials::TerrainVT Readback " + std::to_string(i);
			readback[i] = std::make_unique<Buffer>(stagingDesc, nullptr, name.c_str());
		}

		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_ANISOTROPIC;
		samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxAnisotropy = 8;
		samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
		samplerDesc.MinLOD = 0.0f;
		samplerDesc.MaxLOD = 0.0f;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, sampler.put()));
		Util::SetResourceName(sampler.get(), "ExtendedMaterials::TerrainVT Sampler");

		DX::ThrowIfFailed(globals::d3d::context->QueryInterface(__uuidof(ID3D11DeviceContext1), context1.put_void()));
	} catch (...) {
		logger::error("[Extended Materials] Terrain virtual texture creation failed; it is off");
		pageTable.reset();
		pool.reset();
		scratch.reset();
		requestBuffer.reset();
		for (auto& buffer : readback)
			buffer.reset();
		for (auto& rtv : scratchRTV)
			rtv = nullptr;
		sampler = nullptr;
		context1 = nullptr;
		enabled = false;
		return;
	}

	compress.SetupResources();

	tiles.assign(kTileCount, Tile{});
	resident.clear();
	pending.clear();
	cpuTable.fill(0);
	dirtyMips = (1u << kMips) - 1;
	enabled = true;
}

void TerrainVT::SetupGraph(ORGTerrainVT::Writes& a_writes, uint32_t a_tileRows)
{
	graph = true;
	writes = &a_writes;
	tiles.assign(static_cast<size_t>(kTilesX) * a_tileRows, Tile{});
	resident.clear();
	pending.clear();
	cpuTable.fill(0);
	// The graph's page table is born zero.
	dirtyMips = 0;
	enabled = true;
}

void TerrainVT::ClearShaderCache()
{
	if (feedbackCS.valid()) {
		if (auto* shader = feedbackCS.get())
			shader->Release();
	}
	feedbackCS = {};
	shaderFailed = false;
	compress.ClearShaderCache();
	InvalidateAll();
}

bool TerrainVT::FeedbackShaderReady()
{
	if (shaderFailed)
		return false;
	if (!feedbackCS.valid()) {
		feedbackCS = std::async(std::launch::async, []() {
			return Util::CompileShader(L"Data\\Shaders\\ExtendedMaterials\\TerrainVTFeedback.cs.hlsl", {}, "cs_5_0", "main");
		}).share();
	}
	if (feedbackCS.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		return false;
	if (!feedbackCS.get()) {
		shaderFailed = true;
		logger::error("[Extended Materials] Terrain virtual texture feedback shader failed to compile; it is off");
		return false;
	}
	return true;
}

void TerrainVT::Update()
{
	if (!enabled || graph)
		return;

	RE::TESWorldSpace* worldSpace = LodTerrain::CurrentLandWorldSpace();
	if (worldSpace != lastWorldSpace) {
		lastWorldSpace = worldSpace;
		InvalidateAll();
		// Feedback still in flight names the previous world's pages.
		for (auto& slot : slots)
			slot.submitted = false;
	}

	compress.Poll();
	ReadbackFeedback();

	++counters.frames;
	const auto now = std::chrono::steady_clock::now();
	if (now - lastCountersLog >= std::chrono::seconds(2)) {
		lastCountersLog = now;
		CloseWindow();
	}
}

void TerrainVT::CloseWindow()
{
	shown = counters;
	shown.pending = static_cast<uint32_t>(pending.size());
	for (const auto& tile : tiles) {
		shown.tilesUsed += tile.used;
		shown.tilesReady += tile.ready;
	}
	shown.tileCount = static_cast<uint32_t>(tiles.size());
	if (!delays.empty()) {
		std::ranges::sort(delays);
		shown.delayMedian = delays[delays.size() / 2];
		shown.delayP95 = delays[delays.size() * 95 / 100];
		shown.delayMax = delays.back();
		delays.clear();
	}
	counters = {};
}

void TerrainVT::DispatchFeedback(ID3D11ShaderResourceView* depth)
{
	// No land to page in an interior or outside the world. The graph's feedback is ORGTerrainVT's.
	if (graph || !enabled || !depth || !lastWorldSpace || !FeedbackShaderReady())
		return;

	winrt::com_ptr<ID3D11Resource> resource;
	depth->GetResource(resource.put());
	winrt::com_ptr<ID3D11Texture2D> texture;
	if (FAILED(resource->QueryInterface(texture.put())))
		return;
	D3D11_TEXTURE2D_DESC depthDesc;
	texture->GetDesc(&depthDesc);

	auto* context = globals::d3d::context;
	winrt::com_ptr<ID3D11ComputeShader> oldShader;
	context->CSGetShader(oldShader.put(), nullptr, nullptr);
	ID3D11ShaderResourceView* oldSRV = nullptr;
	context->CSGetShaderResources(0, 1, &oldSRV);
	ID3D11UnorderedAccessView* oldUAV = nullptr;
	context->CSGetUnorderedAccessViews(0, 1, &oldUAV);
	ID3D11Buffer* oldShared[2]{};
	context->CSGetConstantBuffers(5, 2, oldShared);
	ID3D11Buffer* oldFrame = nullptr;
	context->CSGetConstantBuffers(12, 1, &oldFrame);

	const UINT zeros[4]{};
	ID3D11UnorderedAccessView* uav = requestBuffer->uav.get();
	context->ClearUnorderedAccessViewUint(uav, zeros);

	ID3D11Buffer* frameBuffer = *globals::game::perFrame;
	context->CSSetConstantBuffers(12, 1, &frameBuffer);
	ID3D11Buffer* shared[2] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->CSSetConstantBuffers(5, 2, shared);
	context->CSSetShader(static_cast<ID3D11ComputeShader*>(feedbackCS.get()), nullptr, 0);
	context->CSSetShaderResources(0, 1, &depth);
	// The table as terrain samples it this frame, for the pages actually shown (TerrainVTFeedback.cs.hlsl).
	if (dirtyMips)
		UploadPageTable();
	ID3D11ShaderResourceView* table = pageTable->srv.get();
	context->CSSetShaderResources(kPageTableSlot, 1, &table);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	const uint32_t block = kFeedbackDownscale * 8;
	context->Dispatch((depthDesc.Width + block - 1) / block, (depthDesc.Height + block - 1) / block, 1);

	ID3D11ShaderResourceView* noSRV = nullptr;
	context->CSSetShaderResources(0, 1, &noSRV);
	context->CSSetShaderResources(kPageTableSlot, 1, &noSRV);
	const uint32_t frame = globals::state->frameCount;
	const uint32_t slot = frame % 3;
	context->CopyResource(readback[slot]->resource.get(), requestBuffer->resource.get());
	slots[slot] = { true, frame };

	context->CSSetShader(oldShader.get(), nullptr, 0);
	context->CSSetShaderResources(0, 1, &oldSRV);
	context->CSSetUnorderedAccessViews(0, 1, &oldUAV, nullptr);
	context->CSSetConstantBuffers(5, 2, oldShared);
	context->CSSetConstantBuffers(12, 1, &oldFrame);
	if (oldSRV)
		oldSRV->Release();
	if (oldUAV)
		oldUAV->Release();
	for (auto* buffer : oldShared) {
		if (buffer)
			buffer->Release();
	}
	if (oldFrame)
		oldFrame->Release();
}

void TerrainVT::ReadbackFeedback()
{
	auto* context = globals::d3d::context;
	const uint32_t frame = globals::state->frameCount;

	// The newest buffer the GPU has finished, from last frame when it is done already; older ones are superseded.
	int32_t order[3] = { 0, 1, 2 };
	std::ranges::sort(order, [&](int32_t a, int32_t b) { return slots[a].frame > slots[b].frame; });
	int32_t best = -1;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	HRESULT hr = E_FAIL;
	for (const int32_t i : order) {
		if (!slots[i].submitted || slots[i].frame == frame)
			continue;
		hr = context->Map(readback[i]->resource.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
			best = i;
			break;
		}
	}
	if (best < 0)
		return;
	for (auto& slot : slots) {
		if (slot.submitted && slot.frame <= slots[best].frame)
			slot.submitted = false;
	}
	if (FAILED(hr))
		return;
	std::vector<uint32_t> data(kRequestUints);
	std::memcpy(data.data(), mapped.pData, kRequestUints * sizeof(uint32_t));
	context->Unmap(readback[best]->resource.get(), 0);
	DecodeRequests(data.data());
}

void TerrainVT::DecodeRequests(const uint32_t* data)
{
	++readbackSerial;
	++counters.readbacks;
	counters.requestedPerMip = {};
	counters.blocks += data[4];
	counters.directBlocks += data[5];
	counters.coarseBlocks += data[6];
	pending.clear();
	const auto now = std::chrono::steady_clock::now();
	auto before = std::exchange(asked, {});
	for (uint32_t mip = 0; mip < kMips; ++mip) {
		const int32_t originX = static_cast<int32_t>(data[kOriginsOffset + mip * 2]);
		const int32_t originY = static_cast<int32_t>(data[kOriginsOffset + mip * 2 + 1]);
		for (uint32_t word = 0; word < kBitmapUints; ++word) {
			uint32_t bits = data[kHeaderUints + mip * kBitmapUints + word];
			while (bits) {
				const uint32_t index = word * 32 + static_cast<uint32_t>(std::countr_zero(bits));
				bits &= bits - 1;
				const int32_t wrappedX = static_cast<int32_t>(index & (kTableSize - 1));
				const int32_t wrappedY = static_cast<int32_t>(index / kTableSize);
				Page page{ mip, originX + ((wrappedX - originX) & static_cast<int32_t>(kTableSize - 1)),
					originY + ((wrappedY - originY) & static_cast<int32_t>(kTableSize - 1)), 0, 0 };
				++counters.requestedPerMip[mip];
				const auto it = resident.find(Key(mip, page.x, page.y));
				if (it != resident.end()) {
					auto& tile = tiles[it->second];
					tile.lastRequested = readbackSerial;
					if (tile.ready)
						continue;
				}
				if (!Published(page)) {
					const auto key = Key(mip, page.x, page.y);
					const auto first = before.find(key);
					asked.emplace(key, first != before.end() ? first->second : now);
				}
				pending.push_back(page);
			}
		}
	}
	counters.requested = static_cast<uint32_t>(pending.size());
}

void TerrainVT::Evict(uint32_t tileIndex)
{
	auto& tile = tiles[tileIndex];
	if (!tile.used)
		return;
	// Published pages include incomplete ones, which are not ready.
	if (auto* entry = TableEntry(tile.page); *entry == Entry(tile.page)) {
		++counters.entriesCleared;
		*entry = 0;
		dirtyMips |= 1u << tile.page.mip;
	}
	const auto it = resident.find(Key(tile.page.mip, tile.page.x, tile.page.y));
	if (it != resident.end() && it->second == tileIndex)
		resident.erase(it);
	tile = Tile{};
}

int32_t TerrainVT::AllocateTile()
{
	int32_t oldest = -1;
	for (uint32_t i = 0; i < tiles.size(); ++i) {
		if (!tiles[i].used)
			return static_cast<int32_t>(i);
		if (tiles[i].lastRequested + kEvictAge <= readbackSerial && (oldest < 0 || tiles[i].lastRequested < tiles[oldest].lastRequested))
			oldest = static_cast<int32_t>(i);
	}
	if (oldest >= 0) {
		++counters.lruEvicted;
		Evict(static_cast<uint32_t>(oldest));
	} else {
		++counters.allocFailed;
	}
	return oldest;
}

std::vector<TerrainVT::Page> TerrainVT::TakeBakes(float2 eye, const std::function<bool(const Page&)>& bakeable)
{
	std::vector<Page> bakes;
	if (!enabled)
		return bakes;

	std::erase_if(pending, [&](const Page& page) {
		const auto it = resident.find(Key(page.mip, page.x, page.y));
		return it != resident.end() && tiles[it->second].ready;
	});

	const auto distance = [&](const Page& page) {
		const auto rect = page.Rect();
		const double dx = (rect.minX + rect.maxX) * 0.5 - eye.x;
		const double dy = (rect.minY + rect.maxY) * 0.5 - eye.y;
		return dx * dx + dy * dy;
	};
	// A long queue (after a load or a fast turn) drains faster, so pages catch up within a few frames.
	const size_t budget = std::min<size_t>(kBakesPerFrame + pending.size() / kBacklogPerBake, kMaxBakesPerFrame);
	// Nearest first in page sides: the pages covering the most screen, and a coarse fallback before the fine
	// pages around it.
	std::sort(pending.begin(), pending.end(), [&](const Page& a, const Page& b) {
		return distance(a) / (a.Side() * a.Side()) < distance(b) / (b.Side() * b.Side());
	});

	std::vector<Page> deferred;
	size_t next = 0;
	for (; next < pending.size() && bakes.size() < budget; ++next) {
		Page page = pending[next];
		if (!bakeable(page)) {
			++counters.skipped;
			deferred.push_back(page);
			continue;
		}
		const uint64_t key = Key(page.mip, page.x, page.y);
		int32_t index;
		const auto it = resident.find(key);
		if (it != resident.end()) {
			index = static_cast<int32_t>(it->second);
		} else {
			index = AllocateTile();
			if (index < 0) {
				deferred.push_back(page);
				++next;
				break;
			}
			resident[key] = static_cast<uint32_t>(index);
		}
		auto& tile = tiles[index];
		page.tileX = static_cast<uint32_t>(index) % kTilesX;
		page.tileY = static_cast<uint32_t>(index) / kTilesX;
		tile.used = true;
		tile.ready = false;
		tile.page = page;
		tile.lastRequested = readbackSerial;
		// The graph's commit writes the page's entry into the staged slice.
		if (graph)
			dirtyMips |= 1u << page.mip;
		bakes.push_back(page);
	}
	counters.taken += static_cast<uint32_t>(bakes.size());
	// The refused pages keep their place ahead of the ones not reached.
	pending.erase(pending.begin(), pending.begin() + next);
	pending.insert(pending.begin(), deferred.begin(), deferred.end());
	return bakes;
}

TerrainVT::WorldRect TerrainVT::BeginPage(const Page& page)
{
	auto* context = globals::d3d::context;
	ID3D11RenderTargetView* rtvs[kSlices];
	for (uint32_t slice = 0; slice < kSlices; ++slice)
		rtvs[slice] = scratchRTV[slice].get();
	context->OMSetRenderTargets(kSlices, rtvs, nullptr);
	const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(kTileTexels), static_cast<float>(kTileTexels), 0.0f, 1.0f };
	context->RSSetViewports(1, &viewport);
	const D3D11_RECT scissor{ 0, 0, static_cast<LONG>(kTileTexels), static_cast<LONG>(kTileTexels) };
	context->RSSetScissorRects(1, &scissor);
	return page.RectWithBorder();
}

void TerrainVT::FinishPage(const Page& page, bool complete)
{
	if (!enabled || page.tileX >= kTilesX || page.tileY >= kTilesY)
		return;
	auto& tile = tiles[page.tileY * kTilesX + page.tileX];
	// The tile was evicted or reassigned while the page baked.
	if (!tile.used || tile.page.mip != page.mip || tile.page.x != page.x || tile.page.y != page.y)
		return;

	// The graph encodes and copies the tile in the run that uploads this entry (ORGTerrainVT).
	if (!graph) {
		// The scratch tile is read as a shader resource, so it cannot stay bound as a render target.
		globals::d3d::context->OMSetRenderTargets(0, nullptr, nullptr);
		if (!compress.Compress(scratch->srv.get(), pool->resource.get(), page.tileX, page.tileY))
			return;
	}

	tile.ready = complete;
	++(complete ? counters.finished : counters.incomplete);
	tile.lastRequested = readbackSerial;
	if (const auto first = asked.find(Key(page.mip, page.x, page.y)); first != asked.end()) {
		++counters.firstShown;
		delays.push_back(std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - first->second).count());
		asked.erase(first);
	}
	*TableEntry(page) = Entry(page);
	// The graph's entry went up with the bake (TerrainPages).
	if (!graph)
		dirtyMips |= 1u << page.mip;
}

bool TerrainVT::Published(const Page& page)
{
	// Tag and valid bits only: a queued page has no tile yet.
	constexpr uint32_t kTagMask = 0xFFFF0000u;
	return (*TableEntry(page) & kTagMask) == (Entry(page) & kTagMask);
}

void TerrainVT::EndBakes()
{
	globals::d3d::context->OMSetRenderTargets(0, nullptr, nullptr);
	// Terrain drawn later this frame reads the table bound earlier: a tile handed to another page must not
	// show its new content under the old page's entry for a frame.
	if (dirtyMips)
		UploadPageTable();
	auto* flags = globals::game::stateUpdateFlags;
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_VIEWPORT);
}

void TerrainVT::InvalidateWorldRect(float minX, float minY, float maxX, float maxY)
{
	if (!enabled)
		return;
	for (uint32_t i = 0; i < tiles.size(); ++i) {
		if (!tiles[i].used)
			continue;
		const auto rect = tiles[i].page.RectWithBorder();
		if (rect.minX < maxX && rect.maxX > minX && rect.minY < maxY && rect.maxY > minY) {
			// Stale, not evicted: the page keeps showing its old content until it rebakes into the same tile,
			// so a LOD cell or loaded cell arriving never drops its area to a coarser page or vanilla LOD.
			counters.rectEvicted += tiles[i].ready;
			tiles[i].ready = false;
		}
	}
}

void TerrainVT::InvalidateAll()
{
	if (!enabled)
		return;
	for (uint32_t i = 0; i < tiles.size(); ++i) {
		counters.allEvicted += tiles[i].used;
		Evict(i);
	}
	resident.clear();
	pending.clear();
	asked.clear();
}

void TerrainVT::ResetTable(uint32_t a_tileRows)
{
	InvalidateAll();
	tiles.assign(static_cast<size_t>(kTilesX) * a_tileRows, Tile{});
	dirtyMips = (1u << kMips) - 1;
}

void TerrainVT::UploadPageTable()
{
	auto* context = globals::d3d::context;
	for (uint32_t mip = 0; mip < kMips; ++mip) {
		if (!(dirtyMips & (1u << mip)))
			continue;
		// Each mip of the virtual texture is a slice of the table.
		if (graph) {
			writes->WriteTexture(ORGTerrainVT::Target::PageTable, 0, mip, nullptr, &cpuTable[mip * kTableEntries], kTableSize * sizeof(uint32_t));
			continue;
		}
		context->UpdateSubresource(pageTable->resource.get(), D3D11CalcSubresource(0, mip, 1), nullptr,
			&cpuTable[mip * kTableEntries], kTableSize * sizeof(uint32_t), 0);
	}
	dirtyMips = 0;
}

void TerrainVT::Bind(ID3D11DeviceContext* context)
{
	// Nothing D3D11 draws reads the graph's texture.
	if (graph)
		return;
	if (!Enabled()) {
		ID3D11ShaderResourceView* none = nullptr;
		ID3D11SamplerState* noSampler = nullptr;
		context->PSSetShaderResources(kPageTableSlot, 1, &none);
		context->PSSetShaderResources(kPoolSlot, 1, &none);
		context->PSSetSamplers(kSamplerSlot, 1, &noSampler);
		return;
	}
	if (dirtyMips)
		UploadPageTable();
	ID3D11ShaderResourceView* table = pageTable->srv.get();
	ID3D11ShaderResourceView* poolSRV = pool->srv.get();
	ID3D11SamplerState* samplerState = sampler.get();
	context->PSSetShaderResources(kPageTableSlot, 1, &table);
	context->PSSetShaderResources(kPoolSlot, 1, &poolSRV);
	context->PSSetSamplers(kSamplerSlot, 1, &samplerState);
}
