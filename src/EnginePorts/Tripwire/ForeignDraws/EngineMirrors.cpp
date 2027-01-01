#include "Snapshot/Holders.h"

#include "EnginePorts/Tripwire/ForeignDraws/EngineMirrors.h"

#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideDevice.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideObjects.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/D3D.h"

#include <Resources/Resource.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::EngineMirrors
{
	struct Mirror
	{
		winrt::com_ptr<ID3D11Texture2D> source;  // the engine's, kept so its address is never reused for another
		D3D11_TEXTURE2D_DESC shape{};            // the engine texture's when the mirror was made
		std::shared_ptr<SideDevice::RingTexture> texture;
		std::string name;
		UINT mips = 1, layers = 1;
		std::optional<Frame::MemoryDemand::Use> demand;  // an engine texture's that is made on demand
	};

	namespace
	{
		struct View
		{
			winrt::com_ptr<IUnknown> key;   // what the view stands for, kept so its address is never reused
			winrt::com_ptr<IUnknown> side;  // the side device's view on the mirror
			MirrorPtr mirror;
			winrt::com_ptr<ID3D11Texture2D> source;  // SourceOf, for a view handle
		};

		struct Cache
		{
			std::mutex lock;
			std::unordered_map<const void*, MirrorPtr> byTexture;  // engine texture handle -> its current mirror
			std::unordered_map<const void*, View> byHandle;        // engine view handle -> the view on its mirror
			// Cannot be mirrored (logged once each). Kept so a refused address is never another texture's.
			std::unordered_map<const void*, winrt::com_ptr<ID3D11Texture2D>> refused;
		};

		Cache& GetCache()
		{
			static auto* cache = new Cache;  // never destroyed: plugins' lists may still hold views at exit
			return *cache;
		}

		// {A3F1C2D7-5E64-4B0A-9C38-2F7D61B4E095} is a MirrorTag.
		constexpr GUID kMirrorTag{ 0xa3f1c2d7, 0x5e64, 0x4b0a, { 0x9c, 0x38, 0x2f, 0x7d, 0x61, 0xb4, 0xe0, 0x95 } };

		/** @brief The private data that names the mirror of a side-device object. A view keeps its mirror; the mirror's own texture does not. */
		struct MirrorTag final : IUnknown
		{
			MirrorTag(const MirrorPtr& a_mirror, bool a_keep) :
				mirror(a_mirror), kept(a_keep ? a_mirror : nullptr) {}

			std::atomic<ULONG> references{ 1 };
			const std::weak_ptr<Mirror> mirror;
			const MirrorPtr kept;

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_iid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_iid != __uuidof(IUnknown)) {
					*a_out = nullptr;
					return E_NOINTERFACE;
				}
				AddRef();
				*a_out = static_cast<IUnknown*>(this);
				return S_OK;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return references.fetch_add(1, std::memory_order_relaxed) + 1; }
			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG left = references.fetch_sub(1, std::memory_order_acq_rel) - 1;
				if (!left)
					delete this;
				return left;
			}
		};

		void Tag(ID3D11DeviceChild* a_object, const MirrorPtr& a_mirror, bool a_keep)
		{
			auto* const tag = new MirrorTag(a_mirror, a_keep);
			a_object->SetPrivateDataInterface(kMirrorTag, tag);
			tag->Release();
		}

		/** @brief Lists still using a mirror hold it, and a plugin's next bind mirrors its texture again. */
		void EndWorld()
		{
			std::unordered_map<const void*, MirrorPtr> textures;
			std::unordered_map<const void*, View> handles;
			std::unordered_map<const void*, winrt::com_ptr<ID3D11Texture2D>> refused;
			{
				auto& cache = GetCache();
				std::scoped_lock lock(cache.lock);
				textures.swap(cache.byTexture);
				handles.swap(cache.byHandle);
				refused.swap(cache.refused);
			}
		}

		[[maybe_unused]] const bool g_engineMirrorHolders = [] {
			namespace H = ::Snapshot::Holders;
			H::Register({ .name = "ForeignDraws.EngineMirrors", .bound = H::Bound::World, .side = H::Side::Any, .count = [] {
							 auto& cache = GetCache();
							 std::scoped_lock lock(cache.lock);
							 return H::Count{ .items = cache.byTexture.size() + cache.byHandle.size() + cache.refused.size() };
						 },
				.holds = "an engine texture or view reference and its side-device mirror, or a refused texture's reference",
				.end = &EndWorld });
			return true;
		}();

		/** @brief A new image of the same shape (a new version, a move) keeps the mirror. */
		bool SameShape(const Mirror& a_mirror, const D3D11_TEXTURE2D_DESC& a_desc)
		{
			const auto& shape = a_mirror.shape;
			return shape.Width == a_desc.Width && shape.Height == a_desc.Height && shape.MipLevels == a_desc.MipLevels && shape.ArraySize == a_desc.ArraySize &&
			       shape.Format == a_desc.Format && shape.SampleDesc.Count == a_desc.SampleDesc.Count;
		}

		/** @brief Made, or remade for a new shape. Under the side context's lock and the cache's. Null when it cannot be mirrored. */
		MirrorPtr MirrorOfLocked(Cache& a_cache, SideDevice::Backend& a_side, ID3D11Texture2D* a_texture)
		{
			if (!a_texture || a_cache.refused.contains(a_texture))
				return nullptr;
			D3D11_TEXTURE2D_DESC desc{};
			a_texture->GetDesc(&desc);
			// A target made on demand is one texel now. Plugins see it at its full shape, and so is its mirror.
			const auto demand = Targets::DemandTargetOf(a_texture);
			if (demand)
				desc = demand->desc;
			if (auto found = a_cache.byTexture.find(a_texture); found != a_cache.byTexture.end() && SameShape(*found->second, desc))
				return found->second;
			const auto graph = GraphResourceOf(a_texture);
			const auto api = graph ? graph->GetAPIResource() : rhi::Resource{};
			const auto info = Describe(a_texture);
			const std::string name = fmt::format("ForeignDraws::Mirror {}", info.name.empty() ? "engine texture" : info.name);
			if (!graph || !api.GetHandle().valid()) {
				a_cache.refused[a_texture].copy_from(a_texture);
				logger::warn("[ORG] foreign draws: {} has no native image; a plugin's bind or copy of it does nothing", name);
				return nullptr;
			}
			auto texture = desc.SampleDesc.Count == 1 ? a_side.MakeMirror(name.c_str(), desc, api, demand.has_value()) : nullptr;
			if (!texture) {
				// A new shape may succeed where this one failed, so only a texture that never mirrored is refused for good.
				if (!a_cache.byTexture.contains(a_texture)) {
					a_cache.refused[a_texture].copy_from(a_texture);
					logger::warn("[ORG] foreign draws: {} ({}x{}, format {}, {} samples) cannot be mirrored; a plugin's bind or copy of it does nothing", name, desc.Width,
						desc.Height, static_cast<int>(desc.Format), desc.SampleDesc.Count);
				}
				return nullptr;
			}
			auto mirror = std::make_shared<Mirror>();
			mirror->source.copy_from(a_texture);
			mirror->shape = desc;
			mirror->texture = std::move(texture);
			mirror->name = name;
			if (demand)
				mirror->demand = demand->use;
			D3D11_TEXTURE2D_DESC made{};
			mirror->texture->texture->GetDesc(&made);
			mirror->mips = made.MipLevels;
			mirror->layers = made.ArraySize;
			logger::info("[ORG] foreign draws: {} ({}x{}, format {}) mirrored on the side device; native copies it at each present whose lists read it",
				name, made.Width, made.Height, static_cast<int>(made.Format));
			Tag(mirror->texture->texture.get(), mirror, false);
			a_cache.byTexture[a_texture] = mirror;
			return mirror;
		}

		winrt::com_ptr<ID3D11Texture2D> TextureOf(ID3D11View* a_view)
		{
			winrt::com_ptr<ID3D11Resource> resource;
			a_view->GetResource(resource.put());
			return resource ? resource.try_as<ID3D11Texture2D>() : nullptr;
		}

		template <class ViewT, class DescT>
		using CreateView = HRESULT (STDMETHODCALLTYPE ID3D11Device::*)(ID3D11Resource*, const DescT*, ViewT**);

		/** @brief The view on a mirror for an engine view handle. Null when the view's texture cannot be mirrored. */
		template <class ViewT, class DescT>
		ViewT* ViewFor(SideDevice::Backend& a_side, ViewT* a_handle, MirrorPtr& a_used, CreateView<ViewT, DescT> a_create)
		{
			auto& cache = GetCache();
			const SideDevice::ContextLock context(a_side);
			std::lock_guard guard(cache.lock);
			const auto known = cache.byHandle.find(a_handle);
			const auto texture = known != cache.byHandle.end() ? known->second.source : TextureOf(a_handle);
			auto mirror = MirrorOfLocked(cache, a_side, texture.get());
			if (!mirror)
				return nullptr;
			auto& view = cache.byHandle[a_handle];
			view.source = texture;
			if (view.mirror != mirror || !view.side) {
				DescT desc{};
				a_handle->GetDesc(&desc);
				winrt::com_ptr<ViewT> made;
				if (FAILED((a_side.device.get()->*a_create)(mirror->texture->texture.get(), &desc, made.put())) || !made) {
					static std::once_flag s_logged;
					std::call_once(s_logged, [&] { logger::warn("[ORG] foreign draws: a view of {} could not be made on its mirror", mirror->name); });
					cache.byHandle.erase(a_handle);
					return nullptr;
				}
				view.key.copy_from(static_cast<IUnknown*>(a_handle));
				// Kept as the view's own pointer (not a QueryInterface for IUnknown), so it casts back.
				view.side.copy_from(static_cast<IUnknown*>(made.get()));
				view.mirror = mirror;
				// A plugin's getter returns this view, and may bind it again.
				Tag(made.get(), mirror, true);
				SideObjects::Adopt(a_side.device.get(), made.get());
				SideObjects::Adopt(a_side.device.get(), mirror->texture->texture.get());
			}
			a_used = mirror;
			return static_cast<ViewT*>(view.side.get());
		}

		template <class ViewT, class DescT>
		HRESULT CreateOnMirror(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const DescT* a_desc, ViewT** a_out, CreateView<ViewT, DescT> a_create)
		{
			auto* const device = a_side.device.get();
			if (!a_resource || !IsHandle(a_resource))
				return (device->*a_create)(a_resource, a_desc, a_out);
			winrt::com_ptr<ID3D11Texture2D> texture;
			if (FAILED(a_resource->QueryInterface(IID_PPV_ARGS(texture.put()))))
				texture = nullptr;
			auto& cache = GetCache();
			const SideDevice::ContextLock context(a_side);
			std::lock_guard guard(cache.lock);
			const auto mirror = MirrorOfLocked(cache, a_side, texture.get());
			if (!mirror)
				return (device->*a_create)(nullptr, a_desc, a_out);
			const HRESULT result = (device->*a_create)(mirror->texture->texture.get(), a_desc, a_out);
			if (SUCCEEDED(result) && a_out && *a_out) {
				Tag(*a_out, mirror, true);
				// The view's GetResource gives the plugin the mirror.
				SideObjects::Adopt(a_side.device.get(), mirror->texture->texture.get());
			}
			return result;
		}
	}

	ID3D11ShaderResourceView* ShaderResource(SideDevice::Backend& a_side, ID3D11ShaderResourceView* a_handle, MirrorPtr& a_used)
	{
		return ViewFor(a_side, a_handle, a_used, &ID3D11Device::CreateShaderResourceView);
	}

	ID3D11DepthStencilView* DepthStencil(SideDevice::Backend& a_side, ID3D11DepthStencilView* a_handle, MirrorPtr& a_used)
	{
		return ViewFor(a_side, a_handle, a_used, &ID3D11Device::CreateDepthStencilView);
	}

	HRESULT CreateShaderResourceView(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc,
		ID3D11ShaderResourceView** a_out)
	{
		return CreateOnMirror(a_side, a_resource, a_desc, a_out, &ID3D11Device::CreateShaderResourceView);
	}

	HRESULT CreateDepthStencilView(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc,
		ID3D11DepthStencilView** a_out)
	{
		return CreateOnMirror(a_side, a_resource, a_desc, a_out, &ID3D11Device::CreateDepthStencilView);
	}

	ID3D11Texture2D* Texture(SideDevice::Backend& a_side, ID3D11Resource* a_handle, MirrorPtr& a_used)
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (!a_handle || FAILED(a_handle->QueryInterface(IID_PPV_ARGS(texture.put()))))
			return nullptr;
		auto& cache = GetCache();
		const SideDevice::ContextLock context(a_side);
		std::lock_guard guard(cache.lock);
		a_used = MirrorOfLocked(cache, a_side, texture.get());
		return a_used ? a_used->texture->texture.get() : nullptr;
	}

	MirrorPtr Of(ID3D11DeviceChild* a_sideObject)
	{
		winrt::com_ptr<IUnknown> stored;
		UINT size = sizeof(IUnknown*);
		if (!a_sideObject || FAILED(a_sideObject->GetPrivateData(kMirrorTag, &size, stored.put_void())) || size != sizeof(IUnknown*) || !stored)
			return nullptr;
		return static_cast<MirrorTag*>(stored.get())->mirror.lock();
	}

	void Want(const MirrorPtr& a_mirror)
	{
		if (a_mirror && a_mirror->demand)
			Frame::MemoryDemand::Want(*a_mirror->demand);
	}

	winrt::com_ptr<ID3D11Texture2D> EngineTextureOf(ID3D11ShaderResourceView* a_sideView)
	{
		const auto mirror = Of(a_sideView);
		return mirror ? mirror->source : nullptr;
	}

	void Refresh(std::span<const MirrorPtr> a_mirrors)
	{
		if (a_mirrors.empty())
			return;
		struct Copy
		{
			MirrorPtr mirror;
			std::shared_ptr<org::Resource> source;
		};
		auto copies = std::make_shared<std::vector<Copy>>();
		std::vector<ExternalWork::Access> accesses;
		for (const auto& mirror : a_mirrors) {
			auto source = GraphResourceOf(mirror->source.get());
			// After a change of shape this mirror keeps its last copy, since a plugin's view on it cannot follow; the next bind makes a new one. A
			// target made on demand also has another shape while it has no memory.
			D3D11_TEXTURE2D_DESC desc{};
			mirror->source->GetDesc(&desc);
			if (!source || !source->GetAPIResource().GetHandle().valid() || !SameShape(*mirror, desc))
				continue;
			accesses.push_back(org::ExternalClient::Access::CopySource(*source));
			copies->push_back({ mirror, std::move(source) });
		}
		if (copies->empty())
			return;
		ZoneScopedN("CS.ForeignDraws.MirrorCopies");
		// Mirrors are made before the lists that use them, so this waits for submission order only.
		for (const auto& copy : *copies)
			copy.mirror->texture->made.wait(false, std::memory_order_acquire);
		const bool submitted = ExternalWork::SubmitInOrder("foreign draws: engine texture mirrors", accesses, [&](rhi::CommandList& a_list) {
			for (const auto& copy : *copies) {
				const auto target = copy.mirror->texture->image.Get().GetHandle();
				const auto source = copy.source->GetAPIResource().GetHandle();
				const auto rest = copy.mirror->texture->rest;
				rhi::TextureBarrier before{};
				before.texture = target;
				before.range.mipCount = copy.mirror->mips;
				before.range.layerCount = copy.mirror->layers;
				before.beforeLayout = rest;
				before.afterLayout = rhi::ResourceLayout::CopyDest;
				before.afterSync = rhi::ResourceSyncState::Copy;
				before.afterAccess = rhi::ResourceAccessType::CopyDest;
				before.discard = true;
				if (rest != rhi::ResourceLayout::CopyDest)
					a_list.Barriers({ { &before, 1 }, {}, {} });
				for (UINT layer = 0; layer < copy.mirror->layers; ++layer)
					for (UINT mip = 0; mip < copy.mirror->mips; ++mip) {
												const rhi::TextureCopyRegion to{ .texture = target, .mip = mip, .arraySlice = layer };
												const rhi::TextureCopyRegion from{ .texture = source, .mip = mip, .arraySlice = layer };
												a_list.CopyTextureRegion(to, from);
					}
				rhi::TextureBarrier after = before;
				after.beforeLayout = rhi::ResourceLayout::CopyDest;
				after.afterLayout = rest;
				after.beforeSync = rhi::ResourceSyncState::Copy;
				after.beforeAccess = rhi::ResourceAccessType::CopyDest;
				after.afterSync = rhi::ResourceSyncState::All;
				after.afterAccess = rhi::ResourceAccessType::Common;
				after.discard = false;
				if (rest != rhi::ResourceLayout::CopyDest)
					a_list.Barriers({ { &after, 1 }, {}, {} });
			}
			// The side device's commands come later on the same queue and know nothing of these writes.
			auto full = rhi::FullMemoryBarrier();
			rhi::BarrierBatch barriers{};
			barriers.globals = { &full, 1u };
			a_list.Barriers(barriers); }, copies);
		if (!submitted)
			return;
		// The side device submits straight to the queue, so the copy must have left the submission thread.
		RenderGraphRuntime::Get().DrainSubmissions("foreign draws' engine texture mirrors", true);
	}

	void BeginUse(SideDevice::Backend& a_side, std::span<const MirrorPtr> a_mirrors)
	{
		for (const auto& mirror : a_mirrors)
			a_side.BeginUse(*mirror->texture);
	}

	void EndUse(SideDevice::Backend& a_side, std::span<const MirrorPtr> a_mirrors)
	{
		for (const auto& mirror : a_mirrors)
			a_side.EndUse(*mirror->texture);
	}

	void AddUnique(std::vector<MirrorPtr>& a_list, const MirrorPtr& a_mirror)
	{
		if (a_mirror && std::ranges::find(a_list, a_mirror) == a_list.end())
			a_list.push_back(a_mirror);
	}
}
