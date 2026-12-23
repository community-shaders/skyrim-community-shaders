// volk must precede every Vulkan header in this translation unit (ExternalWork.h).
#include <rhi_interop_vulkan.h>
#include "Snapshot/Holders.h"

#include "EnginePorts/Tripwire/ForeignDraws/EngineMirrors.h"

#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideDevice.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideObjects.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/TerrainBlending/ORGTerrainBlending.h"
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
		winrt::com_ptr<ID3D11Texture2D> source;  // the engine's texture handle, kept so its address is never reused for another
		D3D11_TEXTURE2D_DESC shape{};            // the engine texture's description when the mirror was made
		std::shared_ptr<SideDevice::RingTexture> texture;
		std::string name;
		UINT mips = 1, layers = 1;
		std::optional<Frame::MemoryDemand::Use> demand;  // the memory the engine texture waits for, wanted while a plugin uses the mirror
	};

	namespace
	{
		/** @brief A view of a mirror, for a view handle or made by a plugin on the side device. */
		struct View
		{
			winrt::com_ptr<IUnknown> key;   // what the view stands for, kept so its address is never reused
			winrt::com_ptr<IUnknown> side;  // the side device's view on the mirror
			MirrorPtr mirror;
			winrt::com_ptr<ID3D11Texture2D> source;  // a view handle's: the engine texture whose mirror it gets (SourceOf)
		};

		struct Cache
		{
			std::mutex lock;
			std::unordered_map<const void*, MirrorPtr> byTexture;  // engine texture handle -> its current mirror
			std::unordered_map<const void*, View> byHandle;        // engine view handle -> the view on its mirror
			std::unordered_map<const void*, View> made;            // a plugin's side view on a mirror -> its mirror
			// Engine textures that cannot be mirrored (logged once each), kept so a refused address is never another texture's.
			std::unordered_map<const void*, winrt::com_ptr<ID3D11Texture2D>> refused;
		};

		Cache& GetCache()
		{
			static auto* cache = new Cache;  // never destroyed: plugins' lists may still hold views at exit
			return *cache;
		}

		/**
		 * @brief The world's end: lets go of every engine texture and view handle and their mirrors, which lists still using them hold,
		 * and of the views plugins made that only the cache still holds. A plugin's next bind mirrors its texture again.
		 */
		void EndWorld()
		{
			std::unordered_map<const void*, MirrorPtr> textures;
			std::unordered_map<const void*, View> handles;
			std::unordered_map<const void*, winrt::com_ptr<ID3D11Texture2D>> refused;
			std::vector<View> unheld;
			{
				auto& cache = GetCache();
				std::scoped_lock lock(cache.lock);
				textures.swap(cache.byTexture);
				handles.swap(cache.byHandle);
				refused.swap(cache.refused);
				for (auto it = cache.made.begin(); it != cache.made.end();) {
					it->second.key->AddRef();
					if (it->second.key->Release() == 1) {
						unheld.push_back(std::move(it->second));
						it = cache.made.erase(it);
					} else {
						++it;
					}
				}
			}
		}

		[[maybe_unused]] const bool g_engineMirrorHolders = [] {
			namespace H = ::Snapshot::Holders;
			H::Register({ .name = "ForeignDraws.EngineMirrors", .bound = H::Bound::World, .side = H::Side::Any,
				.count = [] {
					auto& cache = GetCache();
					std::scoped_lock lock(cache.lock);
					return H::Count{ .items = cache.byTexture.size() + cache.byHandle.size() + cache.refused.size() };
				},
				.holds = "an engine texture or view reference and its side-device mirror, or a refused texture's reference", .end = &EndWorld });
			H::Register({ .name = "ForeignDraws.PluginViews", .bound = H::Bound::Process, .side = H::Side::Any,
				.count = [] {
					auto& cache = GetCache();
					std::scoped_lock lock(cache.lock);
					return H::Count{ .items = cache.made.size() };
				},
				.limit = "the views plugins still hold: one only the cache holds goes at the world's end",
				.holds = "a view a plugin made on an engine texture's mirror, and the mirror" });
			return true;
		}();

		std::atomic<std::uint64_t> g_copies{ 0 };
		std::atomic<bool> g_anyMade{ false };

		/** @brief Whether a mirror still has its engine texture's shape. A new image of the same shape (a new version, a move) keeps the mirror. */
		bool SameShape(const Mirror& a_mirror, const D3D11_TEXTURE2D_DESC& a_desc)
		{
			const auto& shape = a_mirror.shape;
			return shape.Width == a_desc.Width && shape.Height == a_desc.Height && shape.MipLevels == a_desc.MipLevels && shape.ArraySize == a_desc.ArraySize &&
			       shape.Format == a_desc.Format && shape.SampleDesc.Count == a_desc.SampleDesc.Count;
		}

		/** @brief a_texture's mirror, made or remade (a new shape) under the cache lock. Null when it cannot be mirrored. */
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
				// A new shape may succeed where this one failed (a resize): only a texture that never mirrored is refused for good.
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
			a_cache.byTexture[a_texture] = mirror;
			return mirror;
		}

		/** @brief The engine texture handle a view handle views, with a reference. */
		winrt::com_ptr<ID3D11Texture2D> TextureOf(ID3D11View* a_view)
		{
			winrt::com_ptr<ID3D11Resource> resource;
			a_view->GetResource(resource.put());
			return resource ? resource.try_as<ID3D11Texture2D>() : nullptr;
		}

		/** @brief The format that reads the depth of a depth texture, or DXGI_FORMAT_UNKNOWN. */
		DXGI_FORMAT DepthReadFormat(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R24G8_TYPELESS:
				return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			case DXGI_FORMAT_R32G8X24_TYPELESS:
				return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
			case DXGI_FORMAT_R32_TYPELESS:
				return DXGI_FORMAT_R32_FLOAT;
			default:
				return DXGI_FORMAT_UNKNOWN;
			}
		}

		/**
		 * @brief The engine texture whose mirror a view handle gets. While the render thread draws the world, Terrain Blending has its
		 * blended depth in the engine's main depth view field. A plugin that takes the view on the game thread then means the main depth,
		 * and the blended depth only has memory inside the frame.
		 */
		winrt::com_ptr<ID3D11Texture2D> SourceOf(ID3D11View* a_view)
		{
			auto texture = TextureOf(a_view);
			if (texture && Describe(texture.get()).name == ORGTerrainBlending::kBlendedDepthId) {
				static std::once_flag s_logged;
				std::call_once(s_logged, [] { logger::info("[ORG] foreign draws: a plugin took the main depth's view while it was the blended depth's; it gets the main depth"); });
				auto* const renderer = CS_ENGINE_READ(Renderer, CapturePoint, RE::BSGraphics::Renderer::GetSingleton());
				texture.copy_from(REX::W32::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture));
			}
			return texture;
		}

		/**
		 * @brief The view on a mirror for an engine view handle, made with a_make (the side device's create on the mirror texture with
		 * the handle's description). Null when the view's texture cannot be mirrored.
		 */
		template <class ViewT, class DescT, class MakeFn>
		ViewT* ViewFor(SideDevice::Backend& a_side, ViewT* a_handle, MirrorPtr& a_used, MakeFn&& a_make)
		{
			auto& cache = GetCache();
			std::lock_guard guard(cache.lock);
			const auto known = cache.byHandle.find(a_handle);
			const auto texture = known != cache.byHandle.end() ? known->second.source : SourceOf(a_handle);
			auto mirror = MirrorOfLocked(cache, a_side, texture.get());
			if (!mirror)
				return nullptr;
			auto& view = cache.byHandle[a_handle];
			view.source = texture;
			if (view.mirror != mirror || !view.side) {
				DescT desc{};
				a_handle->GetDesc(&desc);
				if constexpr (std::is_same_v<DescT, D3D11_SHADER_RESOURCE_VIEW_DESC>)
					if (const auto depth = DepthReadFormat(mirror->shape.Format); depth != DXGI_FORMAT_UNKNOWN && desc.Format == DXGI_FORMAT_R32_FLOAT)
						desc.Format = depth;  // the blended depth's view, or already the depth's own format
				winrt::com_ptr<ViewT> made;
				if (FAILED(a_make(mirror->texture->texture.get(), &desc, made.put())) || !made) {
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
				SideObjects::Adopt(a_side.device.get(), made.get());
				SideObjects::Adopt(a_side.device.get(), mirror->texture->texture.get());
				g_anyMade.store(true, std::memory_order_release);
			}
			a_used = mirror;
			return static_cast<ViewT*>(view.side.get());
		}

		/** @brief A plugin's create of a view on an engine texture handle: made on its mirror and remembered. */
		template <class ViewT, class DescT, class MakeFn>
		HRESULT CreateOnMirror(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const DescT* a_desc, ViewT** a_out, MakeFn&& a_make)
		{
			if (!a_resource || !IsHandle(a_resource))
				return a_make(a_resource, a_desc, a_out);
			winrt::com_ptr<ID3D11Texture2D> texture;
			if (FAILED(a_resource->QueryInterface(IID_PPV_ARGS(texture.put()))))
				texture = nullptr;
			auto& cache = GetCache();
			std::lock_guard guard(cache.lock);
			auto mirror = MirrorOfLocked(cache, a_side, texture.get());
			if (!mirror)
				return a_make(nullptr, a_desc, a_out);
			const HRESULT result = a_make(mirror->texture->texture.get(), a_desc, a_out);
			if (SUCCEEDED(result) && a_out && *a_out) {
				auto& view = cache.made[*a_out];
				view.key.copy_from(static_cast<IUnknown*>(*a_out));
				// The view's GetResource gives the plugin the mirror.
				SideObjects::Adopt(a_side.device.get(), mirror->texture->texture.get());
				view.mirror = std::move(mirror);
				g_anyMade.store(true, std::memory_order_release);
			}
			return result;
		}
	}

	ID3D11ShaderResourceView* ShaderResource(SideDevice::Backend& a_side, ID3D11ShaderResourceView* a_handle, MirrorPtr& a_used)
	{
		return ViewFor<ID3D11ShaderResourceView, D3D11_SHADER_RESOURCE_VIEW_DESC>(a_side, a_handle, a_used,
			[&](ID3D11Resource* a_texture, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc, ID3D11ShaderResourceView** a_out) {
				return a_side.device->CreateShaderResourceView(a_texture, a_desc, a_out);
			});
	}

	ID3D11DepthStencilView* DepthStencil(SideDevice::Backend& a_side, ID3D11DepthStencilView* a_handle, MirrorPtr& a_used)
	{
		return ViewFor<ID3D11DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC>(a_side, a_handle, a_used,
			[&](ID3D11Resource* a_texture, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc, ID3D11DepthStencilView** a_out) {
				return a_side.device->CreateDepthStencilView(a_texture, a_desc, a_out);
			});
	}

	HRESULT CreateShaderResourceView(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc,
		ID3D11ShaderResourceView** a_out)
	{
		return CreateOnMirror(a_side, a_resource, a_desc, a_out,
			[&](ID3D11Resource* a_texture, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_d, ID3D11ShaderResourceView** a_o) {
				return a_side.device->CreateShaderResourceView(a_texture, a_d, a_o);
			});
	}

	HRESULT CreateDepthStencilView(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc,
		ID3D11DepthStencilView** a_out)
	{
		return CreateOnMirror(a_side, a_resource, a_desc, a_out,
			[&](ID3D11Resource* a_texture, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_d, ID3D11DepthStencilView** a_o) {
				return a_side.device->CreateDepthStencilView(a_texture, a_d, a_o);
			});
	}

	ID3D11Texture2D* Texture(SideDevice::Backend& a_side, ID3D11Resource* a_handle, MirrorPtr& a_used)
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (!a_handle || FAILED(a_handle->QueryInterface(IID_PPV_ARGS(texture.put()))))
			return nullptr;
		auto& cache = GetCache();
		std::lock_guard guard(cache.lock);
		a_used = MirrorOfLocked(cache, a_side, texture.get());
		return a_used ? a_used->texture->texture.get() : nullptr;
	}

	MirrorPtr OfTexture(const ID3D11Resource* a_sideTexture)
	{
		// A plugin gets a mirror's texture from a view of it.
		if (!a_sideTexture || !g_anyMade.load(std::memory_order_acquire))
			return nullptr;
		auto& cache = GetCache();
		std::lock_guard guard(cache.lock);
		const auto is = [&](const MirrorPtr& a_mirror) { return a_mirror && static_cast<const ID3D11Resource*>(a_mirror->texture->texture.get()) == a_sideTexture; };
		for (const auto& [handle, mirror] : cache.byTexture)
			if (is(mirror))
				return mirror;
		for (const auto& [handle, view] : cache.made)
			if (is(view.mirror))
				return view.mirror;
		return nullptr;
	}

	void Want(const MirrorPtr& a_mirror)
	{
		if (a_mirror && a_mirror->demand)
			Frame::MemoryDemand::Want(*a_mirror->demand);
	}

	MirrorPtr UsedBy(const void* a_sideView)
	{
		if (!a_sideView || !g_anyMade.load(std::memory_order_acquire))
			return nullptr;
		auto& cache = GetCache();
		std::lock_guard guard(cache.lock);
		if (const auto found = cache.made.find(a_sideView); found != cache.made.end())
			return found->second.mirror;
		// A view a getter returned, bound again.
		const auto handed = std::ranges::find_if(cache.byHandle, [&](const auto& a_entry) { return a_entry.second.side.get() == a_sideView; });
		return handed != cache.byHandle.end() ? handed->second.mirror : nullptr;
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
			// The copy reads the image the engine texture has now. Once its shape changed, the next bind makes a new mirror and this
			// one keeps its last copy: a view a plugin made on it cannot follow. A target made on demand has another shape while it
			// has no memory, so its mirror keeps what it holds.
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
		// Submission order only, as for DrainSubmissions below: a mirror was made in an earlier update or this one.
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
				// Every copy writes the whole texture.
				before.discard = true;
				if (rest != rhi::ResourceLayout::CopyDest)
					a_list.Barriers({ { &before, 1 }, {}, {} });
				for (UINT layer = 0; layer < copy.mirror->layers; ++layer)
					for (UINT mip = 0; mip < copy.mirror->mips; ++mip) {
						rhi::TextureCopyRegion to{};
						to.texture = target;
						to.mip = mip;
						to.arraySlice = layer;
						rhi::TextureCopyRegion from{};
						from.texture = source;
						from.mip = mip;
						from.arraySlice = layer;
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
		g_copies.fetch_add(copies->size(), std::memory_order_relaxed);
		// The copy is an entry on the submission thread's queue: the side device submits straight to the queue, so it waits for it.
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

	std::uint64_t Copies()
	{
		return g_copies.load(std::memory_order_relaxed);
	}

	void AddUnique(std::vector<MirrorPtr>& a_list, const MirrorPtr& a_mirror)
	{
		if (a_mirror && std::ranges::find(a_list, a_mirror) == a_list.end())
			a_list.push_back(a_mirror);
	}
}
