#include "HeightPyramidCache.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "RenderGraph/Native/Native.h"
#include "State.h"
#include "Util.h"

namespace
{
	// Mirrors ExtendedMaterialsHeightPyramidLayout.hlsli.
	constexpr uint32_t kPyramidWidth = 192;
	constexpr uint32_t kPyramidHeight = 128;
	constexpr uint32_t kBaseCells = 128;
	constexpr uint32_t kLevels = 8;
	constexpr uint32_t kInfoTexelX = 129;
	constexpr uint32_t kInfoTexelY = 127;
	constexpr uint32_t kGroupSize = 8;

	// Private-data key of the release watcher on a height texture view.
	constexpr GUID kReleaseWatcherGuid = { 0x6b1f2c3e, 0x8d47, 0x4a51, { 0x9e, 0x2b, 0x71, 0x0c, 0x4d, 0x95, 0xa3, 0x6f } };

	uint64_t MakeKey(ID3D11ShaderResourceView* source, uint32_t channel)
	{
		return (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(source)) << 2) | (channel & 3u);
	}
}

/// Cache bookkeeping, shared with the release watchers, which can outlive the cache at shutdown
/// and fire on any thread. D3D is never called while `mutex` is held, so a view released inside
/// D3D cannot deadlock against a build.
struct HeightPyramidCache::Registry
{
	struct Entry
	{
		uint16_t slice;
		uint32_t lastUsedFrame;
	};

	std::mutex mutex;
	std::unordered_map<uint64_t, Entry> entries;
	std::unordered_set<uintptr_t> watched;
	std::vector<uint16_t> freeSlices;

	/** @brief Drops every pyramid of a released view and frees its slices. */
	void Forget(uintptr_t source)
	{
		const std::scoped_lock lock(mutex);
		for (uint32_t channel = 0; channel < 4; ++channel) {
			const auto it = entries.find(MakeKey(reinterpret_cast<ID3D11ShaderResourceView*>(source), channel));
			if (it != entries.end()) {
				freeSlices.push_back(it->second.slice);
				entries.erase(it);
			}
		}
		watched.erase(source);
	}

	/** @brief A free slice, else the least recently used one not used this frame, else kFullRangeSlice. */
	uint16_t Allocate(uint32_t frame)
	{
		if (!freeSlices.empty()) {
			const uint16_t slice = freeSlices.back();
			freeSlices.pop_back();
			return slice;
		}
		auto oldest = entries.end();
		for (auto it = entries.begin(); it != entries.end(); ++it) {
			if (it->second.lastUsedFrame != frame && (oldest == entries.end() || it->second.lastUsedFrame < oldest->second.lastUsedFrame))
				oldest = it;
		}
		if (oldest == entries.end())
			return kFullRangeSlice;
		const uint16_t slice = oldest->second.slice;
		entries.erase(oldest);
		return slice;
	}
};

namespace
{
	/// Rides on a height texture view as D3D private data; when D3D releases the view it releases
	/// this, which forgets the view's pyramids before its address can be reused.
	class ReleaseWatcher final : public IUnknown
	{
	public:
		ReleaseWatcher(std::weak_ptr<HeightPyramidCache::Registry> a_registry, uintptr_t a_source) :
			registry(std::move(a_registry)), source(a_source) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override
		{
			if (!object)
				return E_POINTER;
			if (riid == __uuidof(IUnknown)) {
				*object = static_cast<IUnknown*>(this);
				AddRef();
				return S_OK;
			}
			*object = nullptr;
			return E_NOINTERFACE;
		}

		ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount; }

		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG remaining = --refCount;
			if (remaining == 0) {
				if (auto shared = registry.lock())
					shared->Forget(source);
				delete this;
			}
			return remaining;
		}

	private:
		std::atomic<ULONG> refCount = 1;
		std::weak_ptr<HeightPyramidCache::Registry> registry;
		uintptr_t source;
	};

	/// Saves and restores the compute state a build touches.
	struct ComputeStateBackup
	{
		ID3D11DeviceContext* context;
		ID3D11ComputeShader* shader = nullptr;
		ID3D11Buffer* constantBuffer = nullptr;
		ID3D11ShaderResourceView* resource = nullptr;
		ID3D11UnorderedAccessView* uavs[2]{};

		explicit ComputeStateBackup(ID3D11DeviceContext* a_context) :
			context(a_context)
		{
			context->CSGetShader(&shader, nullptr, nullptr);
			context->CSGetConstantBuffers(0, 1, &constantBuffer);
			context->CSGetShaderResources(0, 1, &resource);
			context->CSGetUnorderedAccessViews(0, 2, uavs);
		}

		~ComputeStateBackup()
		{
			context->CSSetShader(shader, nullptr, 0);
			context->CSSetConstantBuffers(0, 1, &constantBuffer);
			context->CSSetShaderResources(0, 1, &resource);
			context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			if (shader)
				shader->Release();
			if (constantBuffer)
				constantBuffer->Release();
			if (resource)
				resource->Release();
			for (auto* uav : uavs) {
				if (uav)
					uav->Release();
			}
		}

		ComputeStateBackup(const ComputeStateBackup&) = delete;
		ComputeStateBackup& operator=(const ComputeStateBackup&) = delete;
	};
}

void HeightPyramidCache::SetupResources()
{
	auto* device = globals::d3d::device;
	registry = std::make_shared<Registry>();

	UINT support = 0;
	const bool canStore = SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_R8G8_UNORM, &support)) &&
	                      (support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) != 0;

	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = kPyramidWidth;
	desc.Height = kPyramidHeight;
	desc.MipLevels = 1;
	desc.ArraySize = kSliceCount;
	desc.Format = DXGI_FORMAT_R8G8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (canStore ? D3D11_BIND_UNORDERED_ACCESS : 0u);

	try {
		pyramids = std::make_unique<Texture2D>(desc, "ExtendedMaterials::HeightPyramids");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		srvDesc.Texture2DArray.MipLevels = 1;
		srvDesc.Texture2DArray.ArraySize = kSliceCount;
		pyramids->CreateSRV(srvDesc);

		if (canStore) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = desc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.ArraySize = kSliceCount;
			pyramids->CreateUAV(uavDesc);

			D3D11_TEXTURE2D_DESC scratchDesc = desc;
			scratchDesc.ArraySize = 1;
			scratchDesc.Format = DXGI_FORMAT_R32_UINT;
			scratchDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			scratch = std::make_unique<Texture2D>(scratchDesc, "ExtendedMaterials::HeightPyramidScratch");
			D3D11_UNORDERED_ACCESS_VIEW_DESC scratchUAVDesc{};
			scratchUAVDesc.Format = scratchDesc.Format;
			scratchUAVDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			scratch->CreateUAV(scratchUAVDesc);

			buildCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BuildCB>(), "ExtendedMaterials::HeightPyramidBuildCB");
		} else {
			logger::warn("[Extended Materials] R8G8_UNORM UAV stores unsupported; parallax traces without height pyramids");
		}
	} catch (...) {
		logger::error("[Extended Materials] Height pyramid array creation failed; parallax traces without height pyramids");
		pyramids.reset();
		scratch.reset();
		buildCB.reset();
		return;
	}

	// Slice 0: every cell spans the full height range. Its info texel reads as a 128x128 source,
	// one texel per base cell, so the trace still walks it at a fine spacing.
	std::vector<uint8_t> fullRange(kPyramidWidth * kPyramidHeight * 2);
	for (size_t i = 0; i < fullRange.size(); i += 2) {
		fullRange[i] = 0;
		fullRange[i + 1] = 255;
	}
	const size_t info = (kInfoTexelY * kPyramidWidth + kInfoTexelX) * 2;
	fullRange[info] = 7;
	fullRange[info + 1] = 7;
	globals::d3d::context->UpdateSubresource(pyramids->resource.get(), D3D11CalcSubresource(0, kFullRangeSlice, 1), nullptr, fullRange.data(), kPyramidWidth * 2, 0);

	registry->freeSlices.reserve(kSliceCount - 1);
	for (uint32_t slice = kSliceCount - 1; slice > kFullRangeSlice; --slice)
		registry->freeSlices.push_back(static_cast<uint16_t>(slice));
}

void HeightPyramidCache::ClearShaderCache()
{
	// Hot reload calls this from the file watcher thread while the render thread may be building: Acquire drops the
	// shaders before its next build instead.
	clearRequested = true;
}

bool HeightPyramidCache::CanBuild() const
{
	// Native mode's context drops CS's dispatches, so a build there would hand out a slice that was never written.
	return registry && pyramids && pyramids->uav && scratch && buildCB && !shadersFailed && !RenderGraph::Engine::Native::Requested();
}

bool HeightPyramidCache::EnsureShaders()
{
	if (shadersFailed)
		return false;
	static constexpr const char* kPasses[3] = { "0", "1", "2" };
	for (uint32_t pass = 0; pass < 3; ++pass) {
		if (passCS[pass])
			continue;
		passCS[pass].attach(static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\ExtendedMaterials\\HeightPyramid.cs.hlsl", { { "PASS", kPasses[pass] } }, "cs_5_0")));
		if (!passCS[pass]) {
			shadersFailed = true;
			logger::error("[Extended Materials] Height pyramid shader failed to compile; parallax traces without height pyramids");
			return false;
		}
	}
	return true;
}

bool HeightPyramidCache::WatchRelease(ID3D11ShaderResourceView* source)
{
	const auto key = reinterpret_cast<uintptr_t>(source);
	{
		const std::scoped_lock lock(registry->mutex);
		if (registry->watched.contains(key))
			return true;
	}
	auto* watcher = new ReleaseWatcher(registry, key);
	const HRESULT hr = source->SetPrivateDataInterface(kReleaseWatcherGuid, watcher);
	watcher->Release();  // the view holds the only reference now, or none on failure
	if (FAILED(hr))
		return false;
	const std::scoped_lock lock(registry->mutex);
	registry->watched.insert(key);
	return true;
}

uint16_t HeightPyramidCache::Acquire(ID3D11ShaderResourceView* source, uint32_t channel)
{
	if (!source || !registry)
		return kFullRangeSlice;

	const uint32_t frame = globals::state->frameCount;
	const uint64_t key = MakeKey(source, channel);
	{
		const std::scoped_lock lock(registry->mutex);
		if (const auto it = registry->entries.find(key); it != registry->entries.end()) {
			it->second.lastUsedFrame = frame;
			return it->second.slice;
		}
	}

	if (clearRequested.exchange(false)) {
		for (auto& shader : passCS)
			shader = nullptr;
		shadersFailed = false;
	}
	if (!CanBuild() || !EnsureShaders())
		return kFullRangeSlice;

	D3D11_SHADER_RESOURCE_VIEW_DESC sourceDesc{};
	source->GetDesc(&sourceDesc);
	if (sourceDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || !WatchRelease(source))
		return kFullRangeSlice;

	uint16_t slice;
	{
		const std::scoped_lock lock(registry->mutex);
		slice = registry->Allocate(frame);
	}
	if (slice == kFullRangeSlice)
		return kFullRangeSlice;

	Build(globals::d3d::context, source, channel, slice);

	const std::scoped_lock lock(registry->mutex);
	registry->entries[key] = { slice, frame };
	return slice;
}

void HeightPyramidCache::Build(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, uint32_t channel, uint16_t slice)
{
	ZoneScopedN("HeightPyramidCache::Build");
	const ComputeStateBackup backup(context);

	ID3D11Buffer* cb = buildCB->CB();
	ID3D11UnorderedAccessView* uavs[2] = { scratch->uav.get(), pyramids->uav.get() };
	context->CSSetConstantBuffers(0, 1, &cb);
	context->CSSetShaderResources(0, 1, &source);
	context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);

	const auto groups = [](uint32_t texels) { return (texels + kGroupSize - 1) / kGroupSize; };

	// Pass 0: exact bounds of the base cells from the source.
	buildCB->Update(BuildCB{ channel, 0, slice, 0 });
	context->CSSetShader(passCS[0].get(), nullptr, 0);
	context->Dispatch(groups(kBaseCells), groups(kBaseCells), 1);

	// Pass 1: each coarser level from the one below.
	context->CSSetShader(passCS[1].get(), nullptr, 0);
	for (uint32_t level = 1; level < kLevels; ++level) {
		buildCB->Update(BuildCB{ channel, level, slice, 0 });
		const uint32_t cells = kBaseCells >> level;
		context->Dispatch(groups(cells), groups(cells), 1);
	}

	// Pass 2: dilate, quantize outward and write the slice.
	buildCB->Update(BuildCB{ channel, 0, slice, 0 });
	context->CSSetShader(passCS[2].get(), nullptr, 0);
	context->Dispatch(groups(kPyramidWidth), groups(kPyramidHeight), 1);
}

ID3D11ShaderResourceView* HeightPyramidCache::SRV() const
{
	return pyramids ? pyramids->srv.get() : nullptr;
}

void HeightPyramidCache::Bind(ID3D11DeviceContext* context) const
{
	if (!pyramids)
		return;
	ID3D11ShaderResourceView* srv = pyramids->srv.get();
	context->PSSetShaderResources(kTextureSlot, 1, &srv);
}
