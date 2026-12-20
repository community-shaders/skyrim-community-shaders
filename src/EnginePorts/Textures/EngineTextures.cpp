#include "EnginePorts/Textures/EngineTextures.h"
#include "Snapshot/Holders.h"
#include "EnginePorts/Engine.h"
#include "RenderGraph/Native/Native.h"

#include "Utils/Switches.h"

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Globals.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "EnginePorts/Tripwire/GuestDevice.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"
#include "Vram/Debug.h"
#include "Vram/OwnImages.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/MemoryIntrospectionAPI.h>
#include <Render/Runtime/IUploadService.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/TextureDescription.h>
#include <rhi_helpers.h>

#include <DirectXTex.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace RenderGraph::Engine::Textures
{
	namespace
	{
		std::atomic<std::uint64_t> g_created{ 0 }, g_live{ 0 }, g_handles{ 0 }, g_left{ 0 }, g_failed{ 0 };

		// Held weakly, so the engine's references decide the lifetime.
		std::shared_mutex g_registryMutex;
		std::unordered_map<const org::Resource*, std::weak_ptr<const Texture>> g_registry;

		struct Record final : Texture
		{
			rhi::ResourcePtr image;

			~Record() override
			{
				// The graph texture stays unique until here, so no other record has the key.
				if (graph) {
					std::unique_lock lock(g_registryMutex);
					g_registry.erase(graph.get());
				}
				// The import does not own the image, so no import may find it after this.
				RenderGraph::ImageRegistry::Retire(graph.get());
				// Release the graph's import before the image.
				graph.reset();
				image = {};
				g_live.fetch_sub(1, std::memory_order_relaxed);
			}
		};

		/** @brief The wrap failed after DXVK began it, so its stream may name the image. Kept for the session, since nothing says when DXVK is done. Rare and logged. */
		void Abandon(std::shared_ptr<Record> a_record)
		{
			static std::mutex mutex;
			static std::vector<std::shared_ptr<Record>> abandoned;
			std::scoped_lock lock(mutex);
			abandoned.push_back(std::move(a_record));
		}

		/** @brief Freed once DXVK destroys the texture and the GPU is past it. Also safe if the texture refuses the tag. */
		void DropWithTexture(winrt::com_ptr<ID3D11Resource>& a_texture, std::shared_ptr<Record> a_record)
		{
			Tripwire::AttachGraphResource(a_texture.get(), a_record->graph, std::move(a_record));
			a_texture = nullptr;
		}

		void LogOnce(std::atomic<bool>& a_logged, std::string_view a_name, std::string_view a_why)
		{
			if (!a_logged.exchange(true, std::memory_order_relaxed))
				logger::warn("[ORG] engine textures: {} left to the engine: {} (logged once)", a_name, a_why);
		}

		/** @brief Its graph views: an SRV, and a UAV when it binds one, all in its format. */
		RenderGraph::TextureViews ViewsOf(const CreateInfo& a_info, rhi::Format a_format, unsigned short a_channels)
		{
			RenderGraph::TextureViews views;
			views.image = a_format;
			views.srv = a_format;
			if (a_info.bindFlags & D3D11_BIND_UNORDERED_ACCESS)
				views.uav = a_format;
			views.channels = a_channels;
			return views;
		}

		/** @brief Every mip and slice in its format; 0 when DirectXTex cannot size it. */
		std::uint64_t BytesOf(const CreateInfo& a_info)
		{
			std::uint64_t perSlice = 0;
			for (UINT mip = 0; mip < a_info.MipCount(); ++mip) {
				std::size_t row = 0, slice = 0;
				if (FAILED(DirectX::ComputePitch(a_info.format, (std::max)(a_info.width >> mip, 1u), (std::max)(a_info.height >> mip, 1u), row, slice)))
					return 0;
				perSlice += static_cast<std::uint64_t>(slice) * (std::max)(a_info.Depth() >> mip, 1u);
			}
			return perSlice * a_info.Slices();
		}

		/** @brief The VRAM owner of a texture named "Engine::<path>": its folder's, as DXVK's texture-load hook files it. */
		std::string OwnerOf(std::string_view a_name)
		{
			constexpr std::string_view kPrefix = "Engine::";
			const auto path = a_name.starts_with(kPrefix) ? a_name.substr(kPrefix.size()) : a_name;
			// Textures without a file ("Engine::Texture2D 256x256") are the engine's own.
			if (path.starts_with("Texture"))
				return "Game/Engine textures";
			return Vram::Debug::GameTextureOwner(path);
		}

		/** @brief Null when it can. */
		const char* Unsupported(const CreateInfo& a_info)
		{
			if (a_info.dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D && !a_info.Is3D())
				return "not a 2D or 3D texture";
			if (!a_info.width || !a_info.height || !a_info.mips || !a_info.depthOrArraySize)
				return "an empty description";
			if (a_info.usage != D3D11_USAGE_DEFAULT || a_info.cpuAccess || a_info.samples != 1)
				return "not DEFAULT usage with one sample and no CPU access";
			if (a_info.miscFlags & ~UINT(D3D11_RESOURCE_MISC_TEXTURECUBE))
				return "misc flags other than a cube";
			if (a_info.bindFlags & ~UINT(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS))
				return "bind flags other than SRV and UAV";
			if (DirectX::IsTypeless(a_info.format, false) || rhi::helpers::ToRHI(a_info.format) == rhi::Format::Unknown)
				return "a format BasicRHI has no typed equivalent of";
			return nullptr;
		}

		std::atomic<bool> g_loggedUnsupported{ false }, g_loggedFormat{ false }, g_loggedImage{ false }, g_loggedView{ false },
			g_loggedInactive{ false };
	}

	bool Active()
	{
		return Engine::GraphMode() && RenderGraphRuntime::Get().IsActive();
	}

	namespace
	{
		/**
		* @brief Guest mode: a BasicRHI image, which DXVK wraps and fills with the contents in its own stream, imported into the graph
		* in the layout DXVK rests it in. Null on success, else why not.
		*/
		const char* MakeGuest(const CreateInfo& a_info, rhi::Format a_format, const DxvkOrgInteropTextureWrap& a_wrap, const org::TextureDescription& a_graphDesc,
			DxvkOrgInteropResourceInfo& a_out, std::shared_ptr<Record>& a_record, winrt::com_ptr<ID3D11Resource>& a_texture)
		{
			auto& runtime = RenderGraphRuntime::Get();
			auto* host = runtime.Host();
			const auto desc = RenderGraph::ImageDescOf(rhi::ContentLifetime::Persistent, a_info, a_format, a_info.name.c_str());
			if (Vram::CreateOwnImage(org::host::Device(*host), desc, a_record->image) != rhi::Result::Ok || !a_record->image)
				return "BasicRHI could not create the image";
			a_texture = runtime.WrapTexture(a_record->image.Get(), a_wrap, a_out, a_info.name.c_str(), a_info.initialData);
			if (!a_texture) {
				// DXVK's stream may name the image already, and no texture is left to tie it to.
				Abandon(std::move(a_record));
				return "DXVK could not wrap the image";
			}
			a_record->graph = RenderGraph::ImportDxvkTexture(org::host::Device(*host), a_out.image, a_graphDesc, a_info.name.c_str());
			if (!a_record->graph) {
				DropWithTexture(a_texture, std::move(a_record));
				return "the graph cannot import the layout DXVK rests it in";
			}
			return nullptr;
		}

		/**
		* @brief Native mode: an ORG texture (persistent, never aliased) under a native handle. Its contents go through the graphs' upload
		* service, which copies them ahead of the next work that can use it, so nothing waits here. Without contents the handle's wrap
		* zeroes it. Null on success, else why not.
		*/
		const char* MakeNative(const CreateInfo& a_info, rhi::Format a_format, const DxvkOrgInteropTextureWrap& a_wrap, DxvkOrgInteropResourceInfo& a_out,
			Record& a_record, winrt::com_ptr<ID3D11Resource>& a_texture)
		{
			const UINT layers = a_info.Slices();
			auto desc = RenderGraph::DescribeTexture(rhi::ContentLifetime::Persistent, a_info, ViewsOf(a_info, a_format, 4), RenderGraph::ImageEntries::PerSliceAndMip);
			const bool writtenOnce = a_info.writtenOnce && a_info.initialData && a_info.bindFlags == D3D11_BIND_SHADER_RESOURCE;
			if (writtenOnce)
				desc.memoryGroup = org::MemoryGroup::StaticTextures;
			std::shared_ptr<org::PixelBuffer> graph;
			try {
				graph = org::PixelBuffer::CreateShared(desc);
				graph->SetName(a_info.name);
				org::memory::SetResourceOwner(*graph, OwnerOf(a_info.name));
			} catch (const std::exception&) {
				return "ORG could not make the texture";
			}
			const bool contents = a_info.initialData != nullptr;
			a_texture = Native::WrapGraphTexture(graph, a_wrap, a_out, a_info.name.c_str(), contents ? Native::WrapFlags::DeferInitialize : Native::WrapFlags::None);
			if (!a_texture)
				return "native mode could not wrap the ORG texture";
			if (contents) {
				auto* host = RenderGraphRuntime::Get().Host();
				const auto& uploads = host ? org::host::GetRuntime(*host).Uploads() : nullptr;
				if (!uploads)
					return "the graphs have no upload service";
				const UINT subresources = a_info.MipCount() * layers;
				std::vector<rhi::helpers::SubresourceData> sources;
				sources.reserve(subresources);
				for (UINT i = 0; i < subresources; ++i) {
					const auto& source = a_info.initialData[i];
					if (!source.pSysMem)
						return "a subresource has no contents";
					sources.push_back({ source.pSysMem, source.SysMemPitch, source.SysMemSlicePitch });
				}
				uploads->UploadTextureSubresources(org::runtime::UploadTarget::FromShared(graph), a_format, a_info.width, a_info.height,
					a_info.Depth(), a_info.MipCount(), layers, sources.data(), subresources, __FILE__, __LINE__);
				// The queued upload holds the texture, so no move starts before its contents are there.
				if (writtenOnce)
					RenderGraph::Relocation::Seal(graph);
			}
			a_record.graph = std::move(graph);
			return nullptr;
		}
	}

	bool Create(const CreateInfo& a_info, Created& a_out)
	{
		a_out = {};
		if (!Engine::GraphMode())
			return false;
		auto& runtime = RenderGraphRuntime::Get();
		auto* host = runtime.Host();
		if (!Active() || !host) {
			// Made before the render graph started.
			g_left.fetch_add(1, std::memory_order_relaxed);
			LogOnce(g_loggedInactive, a_info.name, "the render graph cannot wrap images with their contents yet");
			return false;
		}
		if (const char* why = Unsupported(a_info)) {
			g_left.fetch_add(1, std::memory_order_relaxed);
			LogOnce(g_loggedUnsupported, a_info.name, why);
			return false;
		}
		const auto fail = [&](std::atomic<bool>& a_logged, std::string_view a_why) {
			g_failed.fetch_add(1, std::memory_order_relaxed);
			if (!a_logged.exchange(true, std::memory_order_relaxed))
				logger::error("[ORG] engine textures: {} ({}, {}x{}, {} mips) could not be made on the render graph: {}. The engine makes it instead (logged once)",
					a_info.name, Util::FormatName(a_info.format), a_info.width, a_info.height, a_info.MipCount(), a_why);
			return false;
		};

		// BasicRHI stores formats the device lacks the way DXVK does, such as A8 as R8, so both agree.
		// What neither can sample, or store to for a UAV, stays the engine's.
		const auto format = rhi::helpers::ToRHI(a_info.format);
		rhi::FormatSupport support{};
		const std::uint32_t needed = rhi::FU_ShaderResource | ((a_info.bindFlags & D3D11_BIND_UNORDERED_ACCESS) ? rhi::FU_UnorderedAccess : rhi::FU_None);
		if (org::host::Device(*host).QueryFormatSupport(format, support) != rhi::Result::Ok || (support.usage & needed) != needed) {
			g_left.fetch_add(1, std::memory_order_relaxed);
			LogOnce(g_loggedFormat, a_info.name, "the device cannot sample (or store to) its format");
			return false;
		}
		if (std::string why; Native::Active() && !Native::CanWrapGraphTexture(a_info.format, a_info.bindFlags, why)) {
			g_left.fetch_add(1, std::memory_order_relaxed);
			// Once per format: one format's texture says nothing about another's.
			static Util::ReasonLog s_formats("[ORG] engine textures: textures of this format stay on the engine's own path, which is not an error", spdlog::level::info);
			s_formats.Report(why, std::format("first seen in {} ({}x{}, {} mips)", a_info.name, a_info.width, a_info.height, a_info.MipCount()));
			return false;
		}
		const auto wrap = RenderGraph::WrapOf(a_info);
		DxvkOrgInteropResourceInfo info{};
		winrt::com_ptr<ID3D11Resource> texture;
		auto record = std::make_shared<Record>();
		g_live.fetch_add(1, std::memory_order_relaxed);
		const auto graphDesc = RenderGraph::DescribeTexture(rhi::ContentLifetime::Persistent, a_info, ViewsOf(a_info, format, 0), RenderGraph::ImageEntries::PerMip);
		if (Native::Active()) {
			if (const char* why = MakeNative(a_info, format, wrap, info, *record, texture))
				return fail(g_loggedImage, why);
		} else if (const char* why = MakeGuest(a_info, format, wrap, graphDesc, info, record, texture)) {
			return fail(g_loggedImage, why);
		}
		// An import of this texture returns this resource instead of importing it again.
		RenderGraph::ImageRegistry::Register(reinterpret_cast<std::uint64_t>(info.image.image), { record->graph, nullptr,
			std::make_shared<const org::TextureDescription>(graphDesc), "EngineTextures", a_info.name, RenderGraph::ImageRegistry::Kind::Made });
		record->name = a_info.name;
		record->dimension = a_info.dimension;
		record->desc.Width = a_info.width;
		record->desc.Height = a_info.height;
		record->desc.MipLevels = a_info.MipCount();
		record->desc.ArraySize = a_info.depthOrArraySize;
		record->desc.Format = a_info.format;
		record->desc.SampleDesc.Count = 1;
		record->desc.Usage = D3D11_USAGE_DEFAULT;
		record->desc.BindFlags = a_info.bindFlags;
		record->desc.MiscFlags = a_info.miscFlags;
		record->components[0] = info.image.components.r;
		record->components[1] = info.image.components.g;
		record->components[2] = info.image.components.b;
		record->components[3] = info.image.components.a;
		record->bytes = BytesOf(a_info);
		record->created = std::chrono::steady_clock::now();

		winrt::com_ptr<ID3D11ShaderResourceView> view;
		if (FAILED(globals::d3d::device->CreateShaderResourceView(texture.get(), &a_info.srv, view.put()))) {
			DropWithTexture(texture, std::move(record));
			return fail(g_loggedView, "D3D11 refused the view");
		}
		Util::SetResourceName(view.get(), "%s SRV", a_info.name.c_str());

		// Attach before anything else holds the objects. The record is freed once DXVK destroyed both and the GPU is past them.
		if (!Tripwire::AttachGraphResource(view.get(), record->graph, record)) {
			view = nullptr;
			DropWithTexture(texture, std::move(record));
			return fail(g_loggedView, "the D3D11 view did not take private data");
		}
		if (!Tripwire::AttachGraphResource(texture.get(), record->graph, record)) {
			// The view's tag holds the record, and the view holds the texture.
			view = nullptr;
			texture = nullptr;
			return fail(g_loggedView, "the D3D11 texture did not take private data");
		}

		// Handles only once every engine bind goes through the guest context.
		winrt::com_ptr<ID3D11Resource> textureHandle;
		winrt::com_ptr<ID3D11ShaderResourceView> viewHandle;
		if (Tripwire::GuestContextInstalled()) {
			Tripwire::Options options;
			options.name = a_info.name;
			options.graph = record->graph;
			options.owner = record;
			if (a_info.Is3D()) {
				D3D11_TEXTURE3D_DESC desc3D{ a_info.width, a_info.height, a_info.depthOrArraySize, a_info.MipCount(), a_info.format, D3D11_USAGE_DEFAULT,
					a_info.bindFlags, 0, a_info.miscFlags };
				textureHandle.copy_from(Tripwire::CreateTexture3D(desc3D, options, texture.as<ID3D11Texture3D>().get()).get());
			} else {
				textureHandle.copy_from(Tripwire::CreateTexture2D(record->desc, options, texture.as<ID3D11Texture2D>().get()).get());
			}
			options.name = a_info.name + " SRV";
			viewHandle = Tripwire::CreateShaderResourceView(textureHandle.get(), a_info.srv, options, view.get());
			g_handles.fetch_add(1, std::memory_order_relaxed);
		}

		{
			std::unique_lock lock(g_registryMutex);
			g_registry[record->graph.get()] = record;
		}
		// Made with contents and SRV-only, so immutable from here. A zeroed texture gets filled later, so it is not.
		if (RenderGraph::UndeclaredAccess::On() && a_info.initialData && a_info.initialData->pSysMem && a_info.bindFlags == D3D11_BIND_SHADER_RESOURCE)
			RenderGraph::UndeclaredAccess::NoteImmutable(record->graph);
		g_created.fetch_add(1, std::memory_order_relaxed);
		if (viewHandle) {
			a_out.texture = std::move(textureHandle);
			a_out.view = std::move(viewHandle);
		} else {
			a_out.texture = std::move(texture);
			a_out.view = std::move(view);
		}
		return true;
	}

	std::shared_ptr<const Texture> Find(const ID3D11ShaderResourceView* a_view)
	{
		if (!a_view || !Engine::GraphMode())
			return nullptr;
		auto graph = Tripwire::GraphResourceOf(a_view);
		if (!graph) {
			// Scaleform makes its own view of every texture it is given, so fall back to the view's texture.
			winrt::com_ptr<ID3D11Resource> resource;
			const_cast<ID3D11ShaderResourceView*>(a_view)->GetResource(resource.put());
			graph = Tripwire::GraphResourceOf(resource.get());
		}
		if (!graph)
			return nullptr;
		std::shared_lock lock(g_registryMutex);
		const auto found = g_registry.find(graph.get());
		return found == g_registry.end() ? nullptr : found->second.lock();
	}

	Stats GetStats()
	{
		Stats stats;
		stats.created = g_created.load(std::memory_order_relaxed);
		stats.live = g_live.load(std::memory_order_relaxed);
		stats.handles = g_handles.load(std::memory_order_relaxed);
		stats.left = g_left.load(std::memory_order_relaxed);
		stats.failed = g_failed.load(std::memory_order_relaxed);
		return stats;
	}

	std::vector<LiveTexture> Live()
	{
		std::vector<std::shared_ptr<const Texture>> held;
		{
			std::shared_lock lock(g_registryMutex);
			held.reserve(g_registry.size());
			for (const auto& [graph, weak] : g_registry)
				if (auto texture = weak.lock())
					held.push_back(std::move(texture));
		}
		// Out of the lock: a record this list held last is destroyed when held goes, and its destructor takes the lock.
		const auto now = std::chrono::steady_clock::now();
		std::vector<LiveTexture> out;
		out.reserve(held.size());
		for (const auto& texture : held) {
			LiveTexture live;
			live.name = texture->name;
			live.resourceId = texture->graph ? texture->graph->GetGlobalResourceID() : 0;
			live.bytes = texture->bytes;
			live.ageSeconds = std::chrono::duration<double>(now - texture->created).count();
			live.dimension = texture->dimension;
			live.desc = texture->desc;
			live.recordReferences = texture.use_count() - 1;  // without this list's own
			live.graphReferences = texture->graph.use_count();
			out.push_back(std::move(live));
		}
		return out;
	}

	namespace
	{
		[[maybe_unused]] const bool g_engineTextureHolders = ::Snapshot::Holders::Register({ .name = "EngineTextures.Records", .bound = ::Snapshot::Holders::Bound::Record,
			.side = ::Snapshot::Holders::Side::Any, .count = [] { return ::Snapshot::Holders::Count{ .items = GetStats().live }; },
			.holds = "the ORG twin of an engine texture, let go when DXVK destroys the D3D11 texture" });
	}
}
