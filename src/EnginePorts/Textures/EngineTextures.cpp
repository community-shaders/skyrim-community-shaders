#include "EnginePorts/Textures/EngineTextures.h"
#include "EnginePorts/Textures/ReadableFormat.h"
#include "RenderGraph/Native/Native.h"
#include "Snapshot/Holders.h"

#include "EnginePorts/Tripwire/Tripwire.h"
#include "Globals.h"
#include "RenderGraph/DxgiFormats.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/MemoryWait.h"
#include "RenderGraph/Native/NativeInterop.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"
#include "Vram/Attribution.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/MemoryIntrospectionAPI.h>
#include <Render/Runtime/IUploadService.h>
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

		std::shared_mutex g_registryMutex;
		std::unordered_map<const org::Resource*, std::weak_ptr<const Texture>> g_registry;

		struct Record final : Texture
		{
			~Record() override
			{
				// No other record has the key until here.
				if (graph) {
					std::unique_lock lock(g_registryMutex);
					g_registry.erase(graph.get());
				}
				// No lookup may find the image after this.
				RenderGraph::ImageRegistry::Retire(graph.get());
				graph.reset();
				g_live.fetch_sub(1, std::memory_order_relaxed);
			}
		};

		/** @brief Freed once the texture is destroyed and the GPU is past it. Also safe if the texture refuses the tag. */
		void DropWithTexture(winrt::com_ptr<ID3D11Resource>& a_texture, std::shared_ptr<Record> a_record)
		{
			// The owner is a copy: an argument that moved the record could run before the one that reads its graph.
			Tripwire::AttachGraphResource(a_texture.get(), a_record->graph, a_record);
			a_texture = nullptr;
		}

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

		/** @brief The VRAM owner of "Engine::<path>": its folder's. */
		std::string OwnerOf(std::string_view a_name)
		{
			constexpr std::string_view kPrefix = "Engine::";
			const auto path = a_name.starts_with(kPrefix) ? a_name.substr(kPrefix.size()) : a_name;
			// Textures without a file ("Engine::Texture2D 256x256") are the engine's own.
			if (path.starts_with("Texture2D ") || path.starts_with("Texture "))
				return "Game/Engine textures";
			return Vram::GameTextureOwner(path);
		}

		/** @brief Why a texture cannot be made here, or null. */
		const char* Unsupported(const CreateInfo& a_info)
		{
			if (a_info.dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D && !a_info.Is3D())
				return "not a 2D or 3D texture";
			if (!a_info.width || !a_info.height || !a_info.mips || !a_info.depthOrArraySize)
				return "an empty description";
			if (a_info.mips > RenderGraph::DxgiFormats::FullMipCount(a_info.width, a_info.height, a_info.Depth()))
				return "more mips than its size has";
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
			g_loggedInactive{ false }, g_loggedConversion{ false };

		/** @brief Whether a render graph texture can have the format, with contents that shaders read as the engine does. */
		bool ReadableAsIs(const rhi::Device& a_device, const CreateInfo& a_info)
		{
			const auto format = rhi::helpers::ToRHI(a_info.format);
			rhi::FormatSupport support{};
			std::string why;
			return format != rhi::Format::Unknown && a_device.QueryFormatSupport(format, support) == rhi::Result::Ok && (support.usage & rhi::FU_ShaderResource) &&
			       Native::CanWrapGraphTexture(a_info.format, a_info.bindFlags, why);
		}

		struct ConvertedContents
		{
			DirectX::ScratchImage image;
			std::vector<D3D11_SUBRESOURCE_DATA> data;  // into image
		};

		/** @brief Every mip and slice of a_info's contents in a_format. */
		HRESULT Convert(const CreateInfo& a_info, DXGI_FORMAT a_format, ConvertedContents& a_out)
		{
			const DirectX::TexMetadata meta{
				.width = a_info.width,
				.height = a_info.height,
				.depth = a_info.Depth(),
				.arraySize = a_info.Slices(),
				.mipLevels = a_info.MipCount(),
				.miscFlags = a_info.IsCube() ? static_cast<std::uint32_t>(DirectX::TEX_MISC_TEXTURECUBE) : 0u,
				.miscFlags2 = 0,
				.format = a_info.format,
				.dimension = a_info.Is3D() ? DirectX::TEX_DIMENSION_TEXTURE3D : DirectX::TEX_DIMENSION_TEXTURE2D,
			};
			std::vector<DirectX::Image> images;
			for (std::size_t slice = 0; slice < meta.arraySize; ++slice)
				for (std::size_t mip = 0; mip < meta.mipLevels; ++mip) {
					const auto& source = a_info.initialData[slice * meta.mipLevels + mip];
					if (!source.pSysMem)
						return E_INVALIDARG;
					auto* pixels = static_cast<std::uint8_t*>(const_cast<void*>(source.pSysMem));
					// A 3D texture's depth slices are images of their own.
					for (std::size_t z = 0; z < (std::max)(meta.depth >> mip, std::size_t{ 1 }); ++z)
						images.push_back({ (std::max)(meta.width >> mip, std::size_t{ 1 }), (std::max)(meta.height >> mip, std::size_t{ 1 }), meta.format, source.SysMemPitch,
							source.SysMemSlicePitch, pixels + z * source.SysMemSlicePitch });
				}
			if (const HRESULT result = DirectX::Convert(images.data(), images.size(), meta, a_format, DirectX::TEX_FILTER_FORCE_NON_WIC, DirectX::TEX_THRESHOLD_DEFAULT, a_out.image);
				FAILED(result))
				return result;
			for (std::size_t slice = 0; slice < meta.arraySize; ++slice)
				for (std::size_t mip = 0; mip < meta.mipLevels; ++mip) {
					const auto* image = a_out.image.GetImage(mip, slice, 0);
					if (!image)
						return E_UNEXPECTED;
					a_out.data.push_back({ image->pixels, static_cast<UINT>(image->rowPitch), static_cast<UINT>(image->slicePitch) });
				}
			return S_OK;
		}
	}

	bool Active() { return RenderGraphRuntime::Get().IsActive(); }

	namespace
	{
		/**
		* @brief An ORG texture (persistent, never aliased) under a native handle. The graphs' upload service copies its contents ahead of the next
		* work that can use it; without contents the handle's wrap zeroes it. Empty on success, else why not. Throws org::OutOfMemory, with
		* a_record untouched.
		*/
		std::string MakeNative(const CreateInfo& a_info, rhi::Format a_format, const NativeTextureWrap& a_wrap, NativeResourceInfo& a_out,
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
			} catch (const org::OutOfMemory&) {
				throw;
			} catch (const std::exception& e) {
				return std::format("ORG could not make the texture: {}", e.what());
			}
			const bool contents = a_info.initialData != nullptr;
			a_texture = Native::WrapGraphTexture(graph, a_wrap, a_out, a_info.name.c_str(), contents ? Native::WrapFlags::DeferInitialize : Native::WrapFlags::None);
			if (!a_texture)
				return "native could not wrap the ORG texture";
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
				try {
					uploads->UploadTextureSubresources(org::runtime::UploadTarget::FromShared(graph), a_format, a_info.width, a_info.height,
						a_info.Depth(), a_info.MipCount(), layers, sources.data(), subresources, __FILE__, __LINE__);
				} catch (const org::OutOfMemory&) {
					throw;
				} catch (const std::exception& e) {
					return std::format("its contents could not be staged: {}", e.what());
				}
				// The queued upload holds the texture, so no move starts before its contents are there.
				if (writtenOnce)
					RenderGraph::Relocation::Seal(graph);
			}
			a_record.graph = std::move(graph);
			return {};
		}
	}

	bool Create(const CreateInfo& a_info, Created& a_out)
	{
		a_out = {};
		auto& runtime = RenderGraphRuntime::Get();
		auto* host = runtime.Host();
		const auto leave = [&](std::atomic<bool>& a_logged, std::string_view a_why) {
			g_left.fetch_add(1, std::memory_order_relaxed);
			if (!a_logged.exchange(true, std::memory_order_relaxed))
				logger::warn("[ORG] engine textures: {} left to the engine: {} (logged once)", a_info.name, a_why);
			return false;
		};
		if (!Active() || !host)
			return leave(g_loggedInactive, "the render graph cannot wrap images with their contents yet");
		if (const auto readable = a_info.convert && a_info.initialData ? ReadableFormatOf(a_info.format) : DXGI_FORMAT_UNKNOWN;
			readable != DXGI_FORMAT_UNKNOWN && !ReadableAsIs(org::host::Device(*host), a_info)) {
			CreateInfo converted = a_info;
			converted.convert = false;
			converted.format = converted.srv.Format = readable;
			// Checked first: the description may be a broken file's.
			if (const char* why = Unsupported(converted))
				return leave(g_loggedUnsupported, why);
			ConvertedContents contents;
			if (const HRESULT result = Convert(a_info, readable, contents); FAILED(result)) {
				a_out.noMemory = result == E_OUTOFMEMORY;
				return leave(g_loggedConversion, std::format("its contents could not be converted from {} (error {:#x})", Util::FormatName(a_info.format), static_cast<std::uint32_t>(result)));
			}
			converted.initialData = contents.data.data();
			static Util::ReasonLog s_converted("[ORG] engine textures: textures of this format are converted when they load, which is not an error", spdlog::level::info);
			s_converted.Report(std::format("{} becomes {}", Util::FormatName(a_info.format), Util::FormatName(readable)),
				std::format("first seen in {} ({}x{}, {} mips)", a_info.name, a_info.width, a_info.height, a_info.MipCount()));
			return Create(converted, a_out);
		}
		if (const char* why = Unsupported(a_info))
			return leave(g_loggedUnsupported, why);
		const auto fail = [&](std::atomic<bool>& a_logged, std::string_view a_why) {
			g_failed.fetch_add(1, std::memory_order_relaxed);
			if (!a_logged.exchange(true, std::memory_order_relaxed))
				logger::error("[ORG] engine textures: {} ({}, {}x{}, {} mips) could not be made on the render graph: {}. The engine makes it instead (logged once)",
					a_info.name, Util::FormatName(a_info.format), a_info.width, a_info.height, a_info.MipCount(), a_why);
			return false;
		};

		// BasicRHI stores formats the device lacks as others, such as A8 as R8.
		const auto format = rhi::helpers::ToRHI(a_info.format);
		rhi::FormatSupport support{};
		const std::uint32_t needed = rhi::FU_ShaderResource | ((a_info.bindFlags & D3D11_BIND_UNORDERED_ACCESS) ? rhi::FU_UnorderedAccess : rhi::FU_None);
		if (org::host::Device(*host).QueryFormatSupport(format, support) != rhi::Result::Ok || (support.usage & needed) != needed)
			return leave(g_loggedFormat, "the device cannot sample (or store to) its format");
		if (std::string why; !Native::CanWrapGraphTexture(a_info.format, a_info.bindFlags, why)) {
			g_left.fetch_add(1, std::memory_order_relaxed);
			// Once per format.
			static Util::ReasonLog s_formats("[ORG] engine textures: textures of this format stay on the engine's own path, which is not an error", spdlog::level::info);
			s_formats.Report(why, std::format("first seen in {} ({}x{}, {} mips)", a_info.name, a_info.width, a_info.height, a_info.MipCount()));
			return false;
		}
		const auto wrap = RenderGraph::WrapOf(a_info);
		NativeResourceInfo info{};
		winrt::com_ptr<ID3D11Resource> texture;
		auto record = std::make_shared<Record>();
		g_live.fetch_add(1, std::memory_order_relaxed);
		const auto graphDesc = RenderGraph::DescribeTexture(rhi::ContentLifetime::Persistent, a_info, ViewsOf(a_info, format, 0), RenderGraph::ImageEntries::PerMip);
		std::string why;
		try {
			why = RenderGraph::WithMemory(a_info.name, RenderGraph::MemoryNeed::CanDoWithout, [&] { return MakeNative(a_info, format, wrap, info, *record, texture); });
		} catch (const org::OutOfMemory& e) {
			why = e.what();
			a_out.noMemory = true;
		}
		if (!why.empty())
			return fail(g_loggedImage, why);
		RenderGraph::ImageRegistry::Register(reinterpret_cast<std::uint64_t>(info.image.image), { record->graph, nullptr,
																									std::make_shared<const org::TextureDescription>(graphDesc), "EngineTextures", a_info.name, RenderGraph::ImageRegistry::Kind::Made });
		record->name = a_info.name;
		record->dimension = a_info.dimension;
		record->desc = {
			.Width = a_info.width,
			.Height = a_info.height,
			.MipLevels = a_info.MipCount(),
			.ArraySize = a_info.depthOrArraySize,
			.Format = a_info.format,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = a_info.bindFlags,
			.MiscFlags = a_info.miscFlags,
		};
		record->srv = a_info.srv;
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

		// Before anything else holds the objects. The record is freed once both are destroyed and the GPU is past them.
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

		Tripwire::Options options;
		options.name = a_info.name;
		options.graph = record->graph;
		options.owner = record;
		if (a_info.Is3D()) {
			const D3D11_TEXTURE3D_DESC desc3D{ a_info.width, a_info.height, a_info.depthOrArraySize, a_info.MipCount(), a_info.format, D3D11_USAGE_DEFAULT,
				a_info.bindFlags, 0, a_info.miscFlags };
			a_out.texture = Tripwire::CreateTexture3D(desc3D, options, texture.as<ID3D11Texture3D>().get());
		} else {
			a_out.texture = Tripwire::CreateTexture2D(record->desc, options, texture.as<ID3D11Texture2D>().get());
		}
		options.name = a_info.name + " SRV";
		a_out.view = Tripwire::CreateShaderResourceView(a_out.texture.get(), a_info.srv, options, view.get());
		g_handles.fetch_add(1, std::memory_order_relaxed);

		{
			std::unique_lock lock(g_registryMutex);
			g_registry[record->graph.get()] = record;
		}
		// Made with contents and SRV-only, so immutable from here.
		if (RenderGraph::UndeclaredAccess::On() && a_info.initialData && a_info.initialData->pSysMem && a_info.bindFlags == D3D11_BIND_SHADER_RESOURCE)
			RenderGraph::UndeclaredAccess::NoteImmutable(record->graph);
		g_created.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	namespace
	{
		std::shared_ptr<const Texture> FindGraph(const std::shared_ptr<org::Resource>& a_graph)
		{
			if (!a_graph)
				return nullptr;
			std::shared_lock lock(g_registryMutex);
			const auto found = g_registry.find(a_graph.get());
			return found == g_registry.end() ? nullptr : found->second.lock();
		}
	}

	std::shared_ptr<const Texture> Find(const ID3D11Resource& a_texture) { return FindGraph(Tripwire::GraphResourceOf(&a_texture)); }

	std::shared_ptr<const Texture> Find(const ID3D11ShaderResourceView* a_view)
	{
		if (!a_view)
			return nullptr;
		auto graph = Tripwire::GraphResourceOf(a_view);
		if (!graph) {
			// Scaleform makes its own view of every texture it is given, so fall back to the view's texture.
			winrt::com_ptr<ID3D11Resource> resource;
			const_cast<ID3D11ShaderResourceView*>(a_view)->GetResource(resource.put());
			graph = Tripwire::GraphResourceOf(resource.get());
		}
		return FindGraph(graph);
	}

	Stats GetStats()
	{
		return {
			.created = g_created.load(std::memory_order_relaxed),
			.live = g_live.load(std::memory_order_relaxed),
			.handles = g_handles.load(std::memory_order_relaxed),
			.left = g_left.load(std::memory_order_relaxed),
			.failed = g_failed.load(std::memory_order_relaxed),
		};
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
			out.push_back({
				.name = texture->name,
				.resourceId = texture->graph ? texture->graph->GetGlobalResourceID() : 0,
				.bytes = texture->bytes,
				.ageSeconds = std::chrono::duration<double>(now - texture->created).count(),
				.dimension = texture->dimension,
				.desc = texture->desc,
				.recordReferences = texture.use_count() - 1,  // without this list's own
				.graphReferences = texture->graph.use_count(),
			});
		}
		return out;
	}

	namespace
	{
		[[maybe_unused]] const bool g_engineTextureHolders = ::Snapshot::Holders::Register({ .name = "EngineTextures.Records", .bound = ::Snapshot::Holders::Bound::Record, .side = ::Snapshot::Holders::Side::Any, .count = [] { return ::Snapshot::Holders::Count{ .items = GetStats().live }; }, .holds = "the ORG twin of an engine texture, let go when the D3D11 texture is destroyed" });
	}
}
