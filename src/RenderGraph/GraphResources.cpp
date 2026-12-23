// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include "Snapshot/Holders.h"

#include "RenderGraph/GraphResources.h"

#include "Globals.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxgiFormats.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "EnginePorts/Engine.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/TextureShape.h"
#include "Utils/D3D.h"
#include "Vram/OwnImages.h"

#include <ORGModuleServices/TexelEncoding.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/RenderGraph/FramePlacement.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/PassBuilders.h>
#include <Render/Runtime/IUploadService.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <vector>

namespace GraphResources
{
	using RenderGraph::TextureShape;

	/** @brief What adoption needs of an exported version: its image, D3D11's wrap of it and the wrap's views. */
	struct PreparedExport
	{
		rhi::Resource image;  // the image the version's graph resource holds
		DxvkOrgInteropTextureWrap wrap{};
		org::TextureDescription views;  // the graph resource's description, for the made-image registry
		std::uint64_t vkImage = 0;      // what the wrap reported
		std::uint32_t layout = 0;
		// The D3D11 wrap and its views. A twin's first version moves them in at once; a later one at adoption.
		// In guest mode the wrap carries the graph resource (AttachGraphResource), so the image outlives DXVK's use of it.
		winrt::com_ptr<ID3D11Resource> d3d11;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		winrt::com_ptr<ID3D11RenderTargetView> rtv;
		winrt::com_ptr<ID3D11DepthStencilView> dsv;
	};

	namespace
	{
		/** @brief The device-level content lifetime of a resource whose contents live a_lifetime. */
		constexpr rhi::ContentLifetime ContentLifetimeOf(Lifetime a_lifetime) noexcept
		{
			switch (a_lifetime) {
			case Lifetime::History:
				return rhi::ContentLifetime::History;
			case Lifetime::Persistent:
				return rhi::ContentLifetime::Persistent;
			case Lifetime::Transient:
			default:
				return rhi::ContentLifetime::Transient;
			}
		}

		/**
		* @brief A resource that could not be made. Graph mode has nothing to draw in its place, so it stops the game there. With the
		* graph off (CS_ORG=0) the error is logged and the caller keeps an empty resource.
		*/
		void Refuse(const std::string& a_name, std::string_view a_why)
		{
			if (RenderGraph::Engine::GraphMode())
				RenderGraph::Fatal("graph resources", fmt::format("{} could not be made: {}", a_name, a_why));
			logger::error("[ORG] {}: not created: {}", a_name, a_why);
		}

		/**
		* @brief Whether the graph runs to make a_name in. Graph mode makes its resources after the runtime started, so a resource asked
		* for before it is fatal there. With the graph off it is logged and false.
		*/
		bool GraphRuns(const std::string& a_name)
		{
			if (RenderGraphRuntime::Get().IsActive())
				return true;
			if (RenderGraph::Engine::GraphMode())
				RenderGraph::Fatal("graph resources", fmt::format("{} was asked for while the render graph does not run", a_name));
			logger::warn("[ORG] {}: not created, the render graph is not active", a_name);
			return false;
		}

		// The most slices a depth texture has, as the engine's shadow maps do (DepthStencilData's eight DSVs).
		constexpr UINT kMaxDepthSlices = 8;

		/** @brief A texture's image and view formats. A typeless depth texture gets its view formats from Texture2D's rule. */
		struct Formats
		{
			DXGI_FORMAT image = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT srv = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;  // depth textures only
		};

		/** @brief All unknown for a depth texture whose format is not a typeless depth format. */
		Formats FormatsOf(const TextureShape& a_shape)
		{
			if (!a_shape.IsDepth())
				return { a_shape.format, a_shape.format, DXGI_FORMAT_UNKNOWN };
			// The image is made in its depth view format.
			const auto depth = RenderGraph::DxgiFormats::DepthFormatsOf(a_shape.format);
			return { depth.dsv, depth.srv, depth.dsv };
		}

		/** @brief A twin's graph views: an SRV, and every other view its bind flags name, in the image's format. */
		RenderGraph::TextureViews ViewsOf(const TextureShape& a_shape)
		{
			const auto formats = FormatsOf(a_shape);
			RenderGraph::TextureViews views;
			views.image = rhi::helpers::ToRHI(formats.image);
			views.srv = rhi::helpers::ToRHI(formats.srv);
			if (a_shape.bindFlags & D3D11_BIND_UNORDERED_ACCESS)
				views.uav = views.image;
			if (a_shape.bindFlags & D3D11_BIND_RENDER_TARGET)
				views.rtv = views.image;
			if (a_shape.IsDepth()) {
				views.dsv = views.image;
				views.channels = 1;
			}
			return views;
		}

		/** @brief Where CreateGraphTexture puts a frame placement candidate, when the placement has room planned for it. */
		struct Place
		{
			std::shared_ptr<const org::FramePlacementVersion> placement;
			std::uint64_t slot = 0;  // IVersionedResource::SlotID
			bool placed = false;     // set by CreateGraphTexture: in the placement's memory, so nothing may write it outside the graphs
		};

		/**
		* @brief A graph-only texture. Transient ones are placed by the graph, others are made now. a_ownMemory makes an aliasable
		* texture now too: a version of a declared Transient texture, which only ORG's frame placement moves into shared memory.
		*/
		std::shared_ptr<org::Resource> CreateGraphTexture(Lifetime a_lifetime, const TextureShape& a_shape, const std::string& a_name, bool a_aliasable,
			std::optional<std::uint64_t> a_pool = std::nullopt, bool a_concurrent = false, bool a_ownMemory = false, bool a_acrossRuns = false,
			Place* a_place = nullptr)
		{
			auto desc = RenderGraph::DescribeTexture(ContentLifetimeOf(a_lifetime), a_shape, ViewsOf(a_shape), RenderGraph::ImageEntries::PerSliceAndMip);
			desc.allowAlias = a_aliasable;
			// The uploader zero-fills a version on its copy queue, which only a concurrent texture allows.
			if (a_concurrent)
				desc.queueSharing = rhi::QueueSharing::Concurrent;
			if (a_aliasable && !a_ownMemory)
				desc.aliasingPoolID = a_pool;
			if (a_place && a_place->placement && a_aliasable && a_ownMemory) {
				// The layout was planned for a version that the uploader may have written, and sharing a texture between queues can
				// change its size. So the place takes either kind.
				for (const bool concurrent : { false, true }) {
					auto placedDesc = desc;
					placedDesc.queueSharing = concurrent ? rhi::QueueSharing::Concurrent : rhi::QueueSharing::Exclusive;
					auto texture = org::PixelBuffer::CreateSharedUnmaterialized(placedDesc);
					texture->SetName(a_name);
					if (a_acrossRuns)
						texture->SetContentAcrossRuns(true);
					if (org::MaterializeAtPlacement(*a_place->placement, a_place->slot, *texture)) {
						a_place->placed = true;
						return texture;
					}
				}
			}
			auto texture = a_aliasable && !a_ownMemory ? org::PixelBuffer::CreateSharedUnmaterialized(desc) : org::PixelBuffer::CreateShared(desc);
			texture->SetName(a_name);
			// Set before any graph plans with it, since frame placement reads it when it places the version.
			if (a_acrossRuns)
				texture->SetContentAcrossRuns(true);
			return texture;
		}

		/**
		* @brief Whether a twin's versions are native-owned (Options::nativeOwned): native mode, a versioned export, and a format the
		* native device can wrap. A format it cannot is logged and keeps the standalone images.
		*/
		bool DecideNativeOwned(const Options& a_options, const TextureShape& a_shape, const std::string& a_name)
		{
			if (!a_options.nativeOwned || !a_options.versioned || a_options.d3d11 == Export::None || !RenderGraph::Engine::Native::Active())
				return false;
			std::string why;
			if (!RenderGraph::Engine::Native::CanWrapGraphTexture(a_shape.format, a_shape.bindFlags, why)) {
				logger::warn("[ORG] {}: its versions stay standalone images, not ORG textures: {}", a_name, why);
				return false;
			}
			return true;
		}

		/** @brief Why the graph cannot make a twin texture of a_shape, or null when it can. */
		const char* WhyNotGraphTexture(const TextureShape& a_shape, Export a_views)
		{
			if (a_shape.usage != D3D11_USAGE_DEFAULT || a_shape.cpuAccess || (a_shape.miscFlags & ~UINT(D3D11_RESOURCE_MISC_TEXTURECUBE)) ||
				rhi::helpers::ToRHI(FormatsOf(a_shape).image) == rhi::Format::Unknown)
				return "graph textures are DEFAULT usage, without CPU access, typed, and only cube misc flags";
			if (a_shape.IsDepth() && (a_shape.Is3D() || a_shape.depthOrArraySize > kMaxDepthSlices || a_shape.samples > 1 || a_shape.miscFlags ||
										 (a_shape.bindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS))))
				return "a graph depth texture is a 2D texture or array of up to 8 slices with one sample, without RTVs or UAVs";
			if (a_shape.Is3D() && (Has(a_views, Export::RTV) || (a_shape.bindFlags & D3D11_BIND_RENDER_TARGET)))
				return "graph 3D textures take no render targets";
			return nullptr;
		}
		static_assert(kMaxDepthSlices == 8, "WhyNotGraphTexture names the slice limit");

		/**
		 * @brief The exported texture's whole-texture views, false when D3D11 refuses one.
		 * Depth views are in explicit formats, since a typeless texture cannot default to them. A depth texture of more than one
		 * slice gets array views of every slice, read from the texture's description.
		 */
		bool CreateTextureViews(ID3D11Resource* a_texture, Export a_export, winrt::com_ptr<ID3D11ShaderResourceView>& a_srv,
			winrt::com_ptr<ID3D11UnorderedAccessView>& a_uav, winrt::com_ptr<ID3D11RenderTargetView>& a_rtv, winrt::com_ptr<ID3D11DepthStencilView>& a_dsv,
			const Formats* a_depth = nullptr)
		{
			auto* device = globals::d3d::device;
			if (a_depth) {
				winrt::com_ptr<ID3D11Texture2D> texture;
				if (FAILED(a_texture->QueryInterface(IID_PPV_ARGS(texture.put()))) || !texture)
					return false;
				D3D11_TEXTURE2D_DESC textureDesc{};
				texture->GetDesc(&textureDesc);
				const UINT slices = (std::max)(textureDesc.ArraySize, 1u);
				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = a_depth->srv;
				D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
				dsvDesc.Format = a_depth->dsv;
				if (slices > 1) {
					srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
					srvDesc.Texture2DArray.MostDetailedMip = 0;
					srvDesc.Texture2DArray.MipLevels = static_cast<UINT>(-1);
					srvDesc.Texture2DArray.FirstArraySlice = 0;
					srvDesc.Texture2DArray.ArraySize = slices;
					dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
					dsvDesc.Texture2DArray.MipSlice = 0;
					dsvDesc.Texture2DArray.FirstArraySlice = 0;
					dsvDesc.Texture2DArray.ArraySize = slices;
				} else {
					srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					srvDesc.Texture2D.MipLevels = static_cast<UINT>(-1);
					dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
				}
				if (Has(a_export, Export::SRV) && FAILED(device->CreateShaderResourceView(a_texture, &srvDesc, a_srv.put())))
					return false;
				return !Has(a_export, Export::DSV) || SUCCEEDED(device->CreateDepthStencilView(a_texture, &dsvDesc, a_dsv.put()));
			}
			if (Has(a_export, Export::DSV))
				return false;
			if (Has(a_export, Export::SRV) && FAILED(device->CreateShaderResourceView(a_texture, nullptr, a_srv.put())))
				return false;
			if (Has(a_export, Export::UAV) && FAILED(device->CreateUnorderedAccessView(a_texture, nullptr, a_uav.put())))
				return false;
			if (Has(a_export, Export::RTV) && FAILED(device->CreateRenderTargetView(a_texture, nullptr, a_rtv.put())))
				return false;
			return true;
		}

		/** @brief A graph buffer. Transient and unexported ones are placed by the graph, others are made now. */
		void PlaceBuffer(org::Buffer& a_buffer, const std::string& a_name, bool a_aliasable)
		{
			a_buffer.SetName(a_name);
			if (a_aliasable)
				a_buffer.SetAllowAlias(true);
			else
				a_buffer.Materialize();
		}

		bool CheckBufferDesc(const D3D11_BUFFER_DESC& a_desc, const std::string& a_name, Export a_export)
		{
			if (!GraphRuns(a_name))
				return false;
			if (a_desc.Usage != D3D11_USAGE_DEFAULT || a_desc.CPUAccessFlags || !a_desc.ByteWidth) {
				Refuse(a_name, "graph buffers are DEFAULT usage, without CPU access, and not empty");
				return false;
			}
			if (Has(a_export, Export::RTV)) {
				Refuse(a_name, "graph buffers take no render target views");
				return false;
			}
			return true;
		}
	}

	namespace
	{
		/**
		* @brief Hands a texture's first contents to the graph's upload service (see Texture2D::Upload). Fatal in graph mode when it
		* cannot; false and logged with the graph off.
		*/
		bool UploadTexture(const std::shared_ptr<org::Resource>& a_texture, const std::string& a_name, DXGI_FORMAT a_format, UINT a_width,
			UINT a_height, UINT a_depth, UINT a_mips, UINT a_arraySize, std::span<const SubresourceData> a_subresources)
		{
			const auto refuse = [&](std::string_view a_why) {
				if (RenderGraph::Engine::GraphMode())
					RenderGraph::Fatal("graph resources", fmt::format("{}'s contents could not be uploaded: {}", a_name, a_why));
				logger::error("[ORG] {}: not uploaded: {}", a_name, a_why);
				return false;
			};
			auto* host = RenderGraphRuntime::Get().Host();
			if (!a_texture || a_subresources.empty() || !host)
				return refuse(!a_texture ? "the texture was not created" : a_subresources.empty() ? "no contents" : "the render graph is not running");
			const auto& uploads = org::host::GetRuntime(*host).Uploads();
			if (!uploads)
				return refuse("the graph has no upload service");
			std::vector<rhi::helpers::SubresourceData> sources;
			sources.reserve(a_subresources.size());
			for (const auto& subresource : a_subresources)
				sources.push_back({ subresource.data, subresource.rowPitch, subresource.slicePitch });
			try {
				uploads->UploadTextureSubresources(org::runtime::UploadTarget::FromShared(a_texture), rhi::helpers::ToRHI(a_format), a_width, a_height,
					a_depth, a_mips, a_arraySize, sources.data(), static_cast<std::uint32_t>(sources.size()), __FILE__, __LINE__);
			} catch (const std::exception& e) {
				return refuse(e.what());
			}
			return true;
		}
	}

	namespace
	{
		/** @brief An exported texture's image before D3D11 wraps it, and the graph description of it without a layout. */
		struct TwinExportImage
		{
			rhi::ResourcePtr image;
			DxvkOrgInteropTextureWrap wrap{};
			org::TextureDescription graphDesc;
		};

		/**
		 * @brief Makes the image of an exported texture. Any thread. Throws when the format has no image format or the image is refused.
		 * a_concurrent makes it usable from every queue, so the uploader's copy queue can zero it (Contents::Zero).
		 */
		TwinExportImage MakeExportImage(Lifetime a_lifetime, const TextureShape& a_shape, const std::string& a_name, bool a_concurrent)
		{
			// A typeless format names no image format, so a depth image uses its DSV's format.
			const auto views = ViewsOf(a_shape);
			if (views.image == rhi::Format::Unknown)
				throw std::runtime_error(fmt::format("format {} has no image format", static_cast<int>(a_shape.format)));
			auto desc = RenderGraph::ImageDescOf(ContentLifetimeOf(a_lifetime), a_shape, views.image, a_name.c_str());
			if (a_concurrent)
				desc.queueSharing = rhi::QueueSharing::Concurrent;
			TwinExportImage made;
			if (Vram::CreateOwnImage(org::host::Device(*RenderGraphRuntime::Get().Host()), desc, made.image) != rhi::Result::Ok || !made.image)
				throw std::runtime_error("the image could not be created");
			made.wrap = RenderGraph::WrapOf(a_shape);
			made.graphDesc = RenderGraph::DescribeTexture(ContentLifetimeOf(a_lifetime), a_shape, views, RenderGraph::ImageEntries::PerMip);
			if (a_concurrent)
				made.graphDesc.queueSharing = rhi::QueueSharing::Concurrent;
			return made;
		}

		/**
		* @brief The graph texture of an exported image, a_info describing it in the layout D3D11 rests it in. Any thread.
		* Takes a_image on success. Null when the layout has no graph equivalent or the import fails, with a_image kept.
		* An import in Common registers itself in ImageRegistry. The caller registers the texture as made once D3D11 has it.
		*/
		std::shared_ptr<org::ExternalTextureResource> MakeExportGraph(rhi::ResourcePtr& a_image, const DxvkOrgInteropImageInfo& a_info,
			org::TextureDescription& a_graphDesc, const std::string& a_name)
		{
			const auto home = RenderGraph::HomeLayoutOf(a_info.layout);
			if (!home)
				return nullptr;
			a_graphDesc.initialLayout = *home;
			if (*home == rhi::ResourceLayout::Common) {
				// Native mode keeps the image in Common and the graph moves it between layouts. Other users go through this resource.
				// The import does not own the image, so the import is released first and then the image.
				struct Kept
				{
					rhi::ResourcePtr image;
					std::shared_ptr<org::ExternalTextureResource> texture;
				};
				auto imported = RenderGraph::ImportDxvkTexture(org::host::Device(*RenderGraphRuntime::Get().Host()), a_info, a_graphDesc, a_name.c_str());
				if (!imported)
					return nullptr;
				auto kept = std::make_shared<Kept>(Kept{ std::move(a_image), std::move(imported) });
				return std::shared_ptr<org::ExternalTextureResource>(kept, kept->texture.get());
			}
			// Guest mode rests the texture in its own layout and the graph moves it into each pass's layout and back.
			auto texture = org::ExternalTextureResource::CreateShared(std::move(a_image), a_graphDesc, false);
			texture->SetName(a_name);
			return texture;
		}

		/** @brief An exported image as D3D11's wrap of it will describe it, in a_layout. Any thread. False when BasicRHI does not say. */
		bool DescribeExportImage(const rhi::Resource& a_image, const DxvkOrgInteropTextureWrap& a_wrap, VkImageLayout a_layout, DxvkOrgInteropImageInfo& a_out)
		{
			a_out = {};
			if (RenderGraph::Backend::IsD3D12()) {
				// D3D12 native mode: the image field carries the ID3D12Resource, as native's wrap gives it.
				rhi::D3D12ResourceInfo info{};
				if (!rhi::QueryNativeResource(a_image, rhi::RHI_IID_D3D12_RESOURCE, &info, sizeof(info)) || !info.resource)
					return false;
				a_out.image = reinterpret_cast<VkImage>(info.resource);
			} else {
				// D3D11 keeps the format, create flags and usage the image was made with.
				rhi::VulkanResourceInfo info{};
				if (!rhi::vulkan::get_resource_info(a_image, info) || !info.resource)
					return false;
				a_out.image = rhi::vulkan::from_native_void<VkImage>(info.resource);
				a_out.format = static_cast<VkFormat>(info.nativeFormat);
				a_out.flags = static_cast<VkImageCreateFlags>(info.flags);
				a_out.usage = static_cast<VkImageUsageFlags>(info.usage);
			}
			const bool is3D = a_wrap.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D;
			a_out.type = is3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
			a_out.extent = { a_wrap.width, a_wrap.height, is3D ? a_wrap.depthOrArraySize : 1u };
			a_out.mipLevels = a_wrap.mipLevels;
			a_out.arrayLayers = is3D ? 1u : a_wrap.depthOrArraySize;
			a_out.samples = static_cast<VkSampleCountFlagBits>(a_wrap.sampleCount);
			a_out.layout = a_layout;
			return true;
		}

		/** @brief A guest export's initial data: every subresource written by a birth's writer, tightly packed, in D3D11's subresource order. */
		struct BirthData
		{
			std::vector<std::vector<std::byte>> bytes;
			std::vector<D3D11_SUBRESOURCE_DATA> subresources;
		};

		/** @brief How MakeExport makes an exported version. */
		struct ExportRecipe
		{
			Lifetime lifetime{};                  // the twin's contents (Options::lifetime)
			bool nativeOwned = false;             // an ORG texture under a native handle (Resource::NativeOwned)
			bool framePlaced = false;             // a native-owned frame placement candidate (Resource::FramePlacedExport)
			Place* place = nullptr;               // native-owned: where the frame placement has it
			bool uploaderWrites = false;          // the uploader writes its first contents on its copy queue, so the image is concurrent
			bool deferInitialize = false;         // native: the wrap does no GPU work (WrapFlags::DeferInitialize) and the image starts Undefined
			std::optional<std::uint32_t> layout;  // the twin's resting layout, which a later version must match; unset for its first
			const BirthData* data = nullptr;      // a guest wrap's first contents, in place of DXVK's zeros
		};

		/** @brief An exported version: its graph resource, and what a twin takes of it. */
		struct MadeExport
		{
			std::shared_ptr<org::GloballyIndexedResource> graph;
			std::shared_ptr<PreparedExport> exported;
		};

		/**
		* @brief The one path an exported texture's version takes, a twin's first and every later one: the graph resource, D3D11's wrap
		* of it and the wrap's views. Native-owned: an ORG texture with a native handle over it. Otherwise: a BasicRHI image that DXVK
		* (guest) or native wraps, imported into the graph in the layout the wrap rests it in. Throws when a step fails. Any thread when
		* a_recipe.layout is set; the render thread for a first version, whose image waits for D3D11 when its graph texture fails.
		* Registers nothing: the twin registers the image once it takes the version.
		*/
		MadeExport MakeExport(const TextureShape& a_shape, const std::string& a_name, Export a_views, const ExportRecipe& a_recipe)
		{
			using WrapFlags = RenderGraph::Engine::Native::WrapFlags;
			const WrapFlags flags = a_recipe.deferInitialize ? WrapFlags::DeferInitialize : WrapFlags::None;
			const bool guest = !RenderGraph::Engine::Native::Active();
			MadeExport made;
			auto exported = std::make_shared<PreparedExport>();
			exported->wrap = RenderGraph::WrapOf(a_shape);
			DxvkOrgInteropResourceInfo wrapped{};
			if (a_recipe.nativeOwned) {
				// Memory of its own. A frame placement candidate is marked aliasable, and only the frame placement moves it.
				auto texture = std::dynamic_pointer_cast<org::PixelBuffer>(
					CreateGraphTexture(a_recipe.lifetime, a_shape, a_name, a_recipe.framePlaced, std::nullopt, a_recipe.uploaderWrites, true, false, a_recipe.place));
				if (!texture)
					throw std::runtime_error("its ORG texture could not be made");
				// A defrag move would leave graph recordings the frame keeps naming the old image's state: on native Vulkan the
				// first frame after a move begins rendering to a moved target that is not in the layout its recording expects.
				// Engine targets stay where they are; the engine's own textures, which only shaders read, move.
				exported->image = RenderGraph::Relocation::PinnedResource(*texture);
				exported->d3d11 = RenderGraph::Engine::Native::WrapGraphTexture(texture, exported->wrap, wrapped, a_name.c_str(), flags);
				if (!exported->d3d11)
					throw std::runtime_error("the native device did not wrap its ORG texture");
				exported->vkImage = reinterpret_cast<std::uint64_t>(wrapped.image.image);
				exported->layout = static_cast<std::uint32_t>(wrapped.image.layout);
				exported->views = texture->GetDescription();
				made.graph = std::move(texture);
			} else {
				auto image = MakeExportImage(a_recipe.lifetime, a_shape, a_name, a_recipe.uploaderWrites);
				exported->image = image.image.Get();
				const auto* data = a_recipe.data ? a_recipe.data->subresources.data() : nullptr;
				std::shared_ptr<org::ExternalTextureResource> texture;
				if (a_recipe.layout) {
					// The graph texture first: once the wrap holds it (below), a failure after the wrap frees nothing early.
					DxvkOrgInteropImageInfo info{};
					if (!DescribeExportImage(exported->image, exported->wrap, static_cast<VkImageLayout>(*a_recipe.layout), info))
						throw std::runtime_error("BasicRHI did not describe its image");
					exported->vkImage = reinterpret_cast<std::uint64_t>(info.image);
					texture = MakeExportGraph(image.image, info, image.graphDesc, a_name);
					if (!texture)
						throw std::runtime_error(fmt::format("the graph could not take it in layout {}", *a_recipe.layout));
					exported->d3d11 = RenderGraphRuntime::Get().WrapTexture(exported->image, exported->wrap, wrapped, a_name.c_str(), data, flags);
					if (!exported->d3d11)
						throw std::runtime_error("D3D11 did not wrap its image");
				} else {
					// A first version: the wrap names the layout every version of the shape class rests in.
					exported->d3d11 = RenderGraphRuntime::Get().WrapTexture(exported->image, exported->wrap, wrapped, a_name.c_str(), data, flags);
					if (!exported->d3d11)
						throw std::runtime_error("D3D11 did not wrap its image");
					exported->vkImage = reinterpret_cast<std::uint64_t>(wrapped.image.image);
					texture = MakeExportGraph(image.image, wrapped.image, image.graphDesc, a_name);
					if (!texture) {
						// D3D11's stream may still initialize the image, so it goes once D3D11 is past this point.
						RenderGraphRuntime::Get().ReleaseAfterD3D11(std::make_shared<rhi::ResourcePtr>(std::move(image.image)));
						throw std::runtime_error(fmt::format("DXVK rests it in layout {}, which the graph has no equivalent of, or the graph could not import it",
							static_cast<int>(wrapped.image.layout)));
					}
				}
				// DXVK may still run the wrap's zero fill after a dropped version lets it go, so the wrap keeps the image.
				if (guest)
					(void)RenderGraph::Engine::Tripwire::AttachGraphResource(exported->d3d11.get(), texture);
				exported->layout = static_cast<std::uint32_t>(wrapped.image.layout);
				if (reinterpret_cast<std::uint64_t>(wrapped.image.image) != exported->vkImage)
					throw std::runtime_error(fmt::format("D3D11 wrapped image 0x{:X}, but it was made as image 0x{:X}",
						reinterpret_cast<std::uint64_t>(wrapped.image.image), exported->vkImage));
				// Nothing moved a deferred native image out of Undefined. A zeroed one leaves the uploader in Common, which the uploader
				// sets; any other starts from Undefined, so its first use, graph or context, discards rather than reads a layout it never had.
				if (a_recipe.deferInitialize && !a_recipe.uploaderWrites)
					texture->SeedInitialLayout(rhi::ResourceLayout::Undefined);
				exported->views = image.graphDesc;
				made.graph = std::move(texture);
			}
			// D3D11 rests every image of a shape class alike, so a later version rests where the first did.
			if (a_recipe.layout && exported->layout != *a_recipe.layout)
				throw std::runtime_error(fmt::format("it was wrapped in layout {}, but the twin rests in layout {}", exported->layout, *a_recipe.layout));
			const auto formats = FormatsOf(a_shape);
			const bool typed = a_shape.Is3D() ? static_cast<bool>(exported->d3d11.try_as<ID3D11Texture3D>()) :
			                                    static_cast<bool>(exported->d3d11.try_as<ID3D11Texture2D>());
			if (!typed || !CreateTextureViews(exported->d3d11.get(), a_views, exported->srv, exported->uav, exported->rtv, exported->dsv,
							  a_shape.IsDepth() ? &formats : nullptr))
				throw std::runtime_error("D3D11 refused a view of the exported texture");
			made.exported = std::move(exported);
			return made;
		}
	}

	namespace
	{
		/** @brief Register may run on the build thread while adoption replaces a twin's resource on the render thread. Register holds it shared. */
		std::shared_mutex& RegisterMutex()
		{
			static std::shared_mutex s_mutex;
			return s_mutex;
		}
	}

	namespace
	{
		/** @brief The live transient twins' names, counted, since two twins may share a name across a resize. */
		struct TransientNames
		{
			std::mutex mutex;
			std::map<std::string, std::uint32_t, std::less<>> names;
		};

		TransientNames& Transients()
		{
			// Never destroyed, since twins are destroyed during static destruction too.
			static auto* names = new TransientNames;
			return *names;
		}
	}

	void NoteTransientName(const std::string& a_name, bool a_live)
	{
		auto& transients = Transients();
		const std::lock_guard lock(transients.mutex);
		if (a_live)
			++transients.names[a_name];
		else if (const auto found = transients.names.find(a_name); found != transients.names.end() && --found->second == 0)
			transients.names.erase(found);
	}

	bool IsTransientName(std::string_view a_name)
	{
		auto& transients = Transients();
		const std::lock_guard lock(transients.mutex);
		return transients.names.contains(a_name);
	}

	namespace
	{
		/** @brief The twins by their slots' ids. Twins come and go on the render thread; the mutex covers those made elsewhere. */
		struct TwinsBySlot
		{
			std::mutex mutex;
			std::unordered_map<std::uint64_t, Resource*> twins;
		};

		TwinsBySlot& Twins()
		{
			// Never destroyed, since twins are destroyed during static destruction too.
			static auto* twins = new TwinsBySlot;
			return *twins;
		}

		[[maybe_unused]] const bool g_twinHolders = ::Snapshot::Holders::Register({ .name = "GraphResources.Twins", .bound = ::Snapshot::Holders::Bound::Process,
			.side = ::Snapshot::Holders::Side::Any,
			.count = [] {
				auto& twins = Twins();
				std::scoped_lock lock(twins.mutex);
				return ::Snapshot::Holders::Count{ .items = twins.twins.size() };
			},
			.limit = "one per feature texture slot; rebuilt on a resize or settings change",
			.holds = "a feature's graph twin of its texture (Transient, History or Persistent)" });

		void NoteSlot(Resource& a_twin, std::uint64_t a_slotID)
		{
			auto& bySlot = Twins();
			const std::lock_guard lock(bySlot.mutex);
			bySlot.twins[a_slotID] = &a_twin;
		}

		void ForgetSlot(const Resource& a_twin, std::uint64_t a_slotID)
		{
			auto& bySlot = Twins();
			const std::lock_guard lock(bySlot.mutex);
			if (const auto found = bySlot.twins.find(a_slotID); found != bySlot.twins.end() && found->second == &a_twin)
				bySlot.twins.erase(found);
		}
	}

	Resource* FindBySlot(std::uint64_t a_slotID)
	{
		auto& bySlot = Twins();
		const std::lock_guard lock(bySlot.mutex);
		const auto found = bySlot.twins.find(a_slotID);
		return found != bySlot.twins.end() ? found->second : nullptr;
	}

	void Resource::AdoptSlot(std::shared_ptr<org::VersionedTexture> a_join)
	{
		JoinSlot(std::move(a_join));
		// An import of the export returns the slot, which passes follow across versions.
		if (slot && graph)
			RenderGraph::ImageRegistry::SetSlot(graph.get(), slot);
	}

	void Resource::JoinSlot(std::shared_ptr<org::VersionedTexture> a_join)
	{
		if (slot)
			ForgetSlot(*this, slot->SlotID());
		slot.reset();
		auto image = std::dynamic_pointer_cast<org::GloballyIndexedResource>(graph);
		if (!options.versioned || Aliasable() || !image)
			return;
		const auto fail = [&](std::string_view a_why) {
			RenderGraph::Fatal("graph resources", fmt::format("{} could not {} its slot: {}", name, a_join ? "join" : "make", a_why));
		};
		try {
			if (!a_join) {
				slot = org::VersionedTexture::CreateImage(std::move(image));
				NoteSlot(*this, slot->SlotID());
				return;
			}
			// A version may change the slice count only through a revision that switches in graphs built for it (ORG array-size
			// versions). A join publishes at once, so it keeps the slot's slice count.
			const auto previous = a_join->CurrentResource();
			if (!previous || previous->GetArraySize() != image->GetArraySize())
				fail(fmt::format("{} slices, not the slot's {}", image->GetArraySize(), previous ? previous->GetArraySize() : 0u));
			const RenderGraph::Frame::Boundary::Caller caller("twin");
			a_join->PublishImage(std::move(image));
			slot = std::move(a_join);
			NoteSlot(*this, slot->SlotID());
		} catch (const std::exception& e) {
			fail(e.what());
		}
	}

	void Resource::Register(org::RenderGraph& a_graph) const
	{
		std::shared_lock lock(RegisterMutex());
		const org::ResourceIdentifier id(name);
		if (slot || bufferSlot) {
			// PublishedResources may have registered the same slot already, and a graph takes one resolver per id. Another
			// resolver under the id is two resources with one name.
			const org::IResourceResolver* mine = slot ? static_cast<const org::IResourceResolver*>(slot.get()) :
			                                            static_cast<const org::IResourceResolver*>(bufferSlot.get());
			if (const auto found = a_graph._resolverMap.find(id); found != a_graph._resolverMap.end()) {
				if (found->second.get() != mine)
					RenderGraph::Fatal(fmt::format("registering {} with a graph", name), "another resolver is registered under its id");
				return;
			}
			if (slot)
				a_graph.RegisterResolver(id, slot);
			else
				a_graph.RegisterResolver(id, bufferSlot);
			return;
		}
		if (!graph)
			return;
		if (a_graph._resolverMap.contains(id))
			RenderGraph::Fatal(fmt::format("registering {} with a graph", name), "a versioned slot is registered under its id");
		// The same twin from two clients is one registration. Another resource under the name is fatal.
		if (const auto registered = a_graph.RegisteredResource(id)) {
			if (registered != graph)
				RenderGraph::Fatal(fmt::format("registering {} with a graph", name), fmt::format("{} is registered under its id", registered->GetName()));
			return;
		}
		a_graph.RegisterResource(id, graph);
	}

	void Resource::Reset()
	{
		// Release the D3D11 side first, since nothing of D3D11 may outlive the memory it views.
		srv = nullptr;
		uav = nullptr;
		rtv = nullptr;
		dsv = nullptr;
		const bool exported = d3d11 != nullptr;
		d3d11 = nullptr;
		RenderGraph::ImageRegistry::Retire(graph.get());
		if (exported && graph)
			RenderGraphRuntime::Get().ReleaseAfterD3D11(std::move(graph));
		graph.reset();
		// The slot's versions keep their textures while a frame or a recording holds them.
		if (slot)
			ForgetSlot(*this, slot->SlotID());
		slot.reset();
		bufferSlot.reset();
	}

	bool Resource::ShapeAt(const Extent&, TextureShape&) const
	{
		return false;
	}

	const char* Resource::NotPreparableCause(const Extent& a_next, TextureShape& a_shape) const
	{
		if (!options.versioned)
			return "it is not versioned";
		if (Aliasable())
			return "it is transient and aliased, so it has no versions";
		if (!slot)
			return "it has no version slot (it was not created)";
		if (!graph)
			return "it has no graph resource (it was not created, or it was reset)";
		if (Exported() && !d3d11)
			return "its D3D11 export does not exist";
		if (!ShapeAt(a_next, a_shape))
			return "the extent changes its shape class (its mip count, a cube's faces, or whether its views are arrays), or it is not a texture";
		return nullptr;
	}

	std::optional<std::string> Resource::WhyNotPreparable(const Extent& a_next) const
	{
		std::shared_lock lock(RegisterMutex());
		TextureShape shape{};
		if (const char* cause = NotPreparableCause(a_next, shape))
			return std::string(cause);
		return std::nullopt;
	}

	/** @brief What Prepare reads of a twin, copied on the render thread. */
	struct PreparePlan
	{
		std::shared_ptr<org::VersionedTexture> slot;
		std::string name;
		TextureShape shape{};
		std::uint32_t layout = 0;
		bool exported = false;
		Export d3d11 = Export::None;  // the views the export makes
		Lifetime lifetime = Lifetime::Transient;
		RenderGraph::Frame::Birth birth;  // Options::birth
		Extent extent{};
		const void* twin = nullptr;
		bool nativeOwned = false;  // Resource::NativeOwned
		bool framePlaced = false;  // Resource::FramePlacedExport
		bool acrossRuns = false;   // Resource::ContentAcrossRuns
		std::shared_ptr<const org::FramePlacementVersion> placement;  // where to make the version, when it has the twin
	};

	namespace
	{
		/** @brief Whether the lane can write a version of a_shape: single-sampled colour. */
		bool BirthWritable(const TextureShape& a_shape)
		{
			return !a_shape.IsDepth() && a_shape.samples <= 1;
		}

		/** @brief The texel bytes of a_shape's format, or 0 when it has no encoding (org::services::EncodeTexel). */
		std::uint32_t TexelBytesOf(const TextureShape& a_shape)
		{
			return org::services::EncodedTexelBytes(rhi::helpers::ToRHI(a_shape.format));
		}

		/**
		* @brief The writer of a Value or Fill birth for a_shape's format. Value repeats one encoded texel (org::services::ValueFillWriter);
		* Fill calls the birth's writer. Null for another birth or a format with no encoding. Any thread.
		*/
		TexelWriter BirthWriterOf(const RenderGraph::Frame::Birth& a_birth, const TextureShape& a_shape)
		{
			using Kind = RenderGraph::Frame::Birth::Kind;
			const rhi::Format format = rhi::helpers::ToRHI(a_shape.format);
			const std::uint32_t bytes = org::services::EncodedTexelBytes(format);
			if (!bytes)
				return {};
			if (a_birth.GetKind() == Kind::Value)
				return org::services::ValueFillWriter(format, a_birth.GetValue());
			if (a_birth.GetKind() == Kind::Fill && a_birth.GetFill())
				return [fill = a_birth.GetFill(), bytes](std::uint32_t a_mip, std::uint32_t a_slice, std::uint32_t a_width, std::uint32_t a_rows, std::uint32_t a_depth,
						   std::uint32_t a_rowPitch, std::byte* a_destination) {
					if (a_rowPitch < a_width * bytes)
						return false;
					return (*fill)(a_mip, a_slice, a_width, a_rows, a_depth, a_rowPitch, a_destination);
				};
			return {};
		}

		bool MakeBirthData(const TextureShape& a_shape, const TexelWriter& a_writer, BirthData& a_out)
		{
			const std::uint32_t texel = TexelBytesOf(a_shape);
			if (!texel || !a_writer)
				return false;
			const UINT mips = a_shape.MipCount();
			const UINT slices = a_shape.Slices();
			for (UINT slice = 0; slice < slices; ++slice)
				for (UINT mip = 0; mip < mips; ++mip) {
					const UINT width = (std::max)(a_shape.width >> mip, 1u);
					const UINT height = (std::max)(a_shape.height >> mip, 1u);
					const UINT depth = a_shape.Is3D() ? (std::max)(a_shape.depthOrArraySize >> mip, 1u) : 1u;
					const UINT rowPitch = width * texel;
					auto& bytes = a_out.bytes.emplace_back(static_cast<std::size_t>(rowPitch) * height * depth);
					if (!a_writer(mip, slice, width, height, depth, rowPitch, bytes.data()))
						return false;
					a_out.subresources.push_back({ bytes.data(), rowPitch, rowPitch * height });
				}
			return true;
		}
	}

	RenderGraph::Frame::Birth Resource::BirthOf() const
	{
		TextureShape shape{};
		{
			std::shared_lock lock(RegisterMutex());
			if (!ShapeAt(CurrentExtent(), shape))
				return RenderGraph::Frame::Birth::Undefined();
		}
		return options.birth.Resolved(options.lifetime == Lifetime::History, BirthWritable(shape));
	}

	std::optional<std::string> Resource::WhyUnborn() const
	{
		using Kind = RenderGraph::Frame::Birth::Kind;
		const auto kind = options.birth.GetKind();
		if (kind == Kind::Unset || kind == Kind::Undefined)
			return std::nullopt;
		TextureShape shape{};
		{
			std::shared_lock lock(RegisterMutex());
			if (!ShapeAt(CurrentExtent(), shape))
				return std::string("only a texture has a birth");
		}
		if (!slot)
			return std::string("only a declared texture has a birth: its versions are made on the revision lane");
		if (!BirthWritable(shape))
			return std::string("a depth or multisampled texture is born Undefined; its first writer clears it");
		if (kind == Kind::Zero)
			return std::nullopt;
		if (!TexelBytesOf(shape))
			return fmt::format("format {} has no texel encoding for a Value or Fill birth", static_cast<int>(shape.format));
		if (kind == Kind::Fill && !options.birth.GetFill())
			return std::string("its Fill birth has no function");
		return std::nullopt;
	}

	std::shared_ptr<const PreparePlan> Resource::PlanPrepare(const Extent& a_next) const
	{
		return PlanPrepare(a_next, nullptr);
	}

	std::shared_ptr<const PreparePlan> Resource::PlanPrepare(const Extent& a_next, std::shared_ptr<const org::FramePlacementVersion> a_placement) const
	{
		auto plan = std::make_shared<PreparePlan>();
		// Only a twin's own adoption changes what is read here, so the lock is held briefly and never while memory is made.
		std::shared_lock lock(RegisterMutex());
		if (NotPreparableCause(a_next, plan->shape))
			return nullptr;
		plan->slot = slot;
		plan->name = name;
		plan->layout = exportLayout;
		plan->exported = Exported();
		plan->d3d11 = options.d3d11;
		plan->lifetime = options.lifetime;
		plan->birth = options.birth;
		plan->extent = a_next;
		plan->twin = this;
		plan->nativeOwned = nativeOwned;
		plan->framePlaced = FramePlacedExport();
		plan->acrossRuns = ContentAcrossRuns();
		plan->placement = std::move(a_placement);
		return plan;
	}

	PreparedVersion Resource::Prepare(const Extent& a_next) const
	{
		const auto plan = PlanPrepare(a_next);
		return plan ? Prepare(*plan) : PreparedVersion{};
	}

	PreparedVersion Resource::Prepare(const PreparePlan& a_plan)
	{
		ZoneScopedN("CS.Frame.Revision.Prepare");
		const auto& name = a_plan.name;
		const auto& a_next = a_plan.extent;
		PreparedVersion prepared;
		prepared.slot = a_plan.slot;
		prepared.extent = a_next;
		prepared.twin = a_plan.twin;
		const auto failure = [&](std::string_view a_why) {
			return std::runtime_error(fmt::format("{}: no version at {}x{}x{}: {}", name, a_next[0], a_next[1], a_next[2], a_why));
		};
		const TextureShape& next = a_plan.shape;
		// The birth (Frame/Birth.h), made before the revision is ready:
		// - graph-only: the uploader zeroes or fills the version on its copy queue;
		// - guest export: DXVK's wrap queues zeros, or the birth's data, in its stream before any graph use;
		// - native export: the wrap does nothing on the GPU (WrapFlags::DeferInitialize), so the uploader zeroes or fills a colour
		//   version. An Undefined one is zeroed too, for the D3D11 readers that bind it.
		// The uploader cannot write depth or multisampled images; those are born Undefined and their first writer clears them.
		using BirthKind = RenderGraph::Frame::Birth::Kind;
		const bool native = RenderGraph::Engine::Native::Active();
		const bool writable = BirthWritable(next);
		const auto birth = a_plan.birth.Resolved(a_plan.lifetime == Lifetime::History, writable);
		if (birth.Writes() && !writable)
			throw failure("a depth or multisampled texture is born Undefined");
		const bool filled = birth.GetKind() == BirthKind::Value || birth.GetKind() == BirthKind::Fill;
		TexelWriter writer;
		if (filled) {
			writer = BirthWriterOf(birth, next);
			if (!writer)
				throw failure("its birth has no texel encoding in its format");
		}
		const bool nativeWrites = native && a_plan.exported && writable;
		if (!a_plan.exported || nativeWrites)
			prepared.contents = filled ? (birth.GetKind() == BirthKind::Value ? Contents::Value : Contents::Fill) :
			                             (birth.Writes() || nativeWrites ? Contents::Zero : Contents::Undefined);
		// The uploader writes a Value through OMS's value fill (MakeTextureVersions), the same writer the guest export's data takes.
		if (prepared.contents == Contents::Value) {
			prepared.value = birth.GetValue();
			prepared.valueFormat = next.format;
		}
		if (prepared.contents == Contents::Fill)
			prepared.fill = writer;
		Place place{ a_plan.placement, a_plan.slot ? a_plan.slot->SlotID() : 0 };
		// A version at a place shares its memory with what runs now, so it is born undefined: its first write in the frame comes before
		// any read, or the frame placement would not have placed it.
		const auto notePlaced = [&] {
			prepared.placed = place.placed;
			if (place.placed)
				prepared.contents = Contents::Undefined;
		};
		if (!a_plan.exported) {
			try {
				prepared.resource = std::dynamic_pointer_cast<org::GloballyIndexedResource>(
					CreateGraphTexture(a_plan.lifetime, next, name, a_plan.lifetime == Lifetime::Transient, std::nullopt, prepared.contents != Contents::Undefined, true,
						a_plan.acrossRuns, &place));
				notePlaced();
			} catch (const std::exception& e) {
				throw failure(e.what());
			}
			if (!prepared.resource)
				throw failure("the graph texture could not be made");
			return prepared;
		}
		// The D3D11 wrap and views, here on the lane, so adoption only moves pointers. A guest export born with a value or
		// contents takes them as the wrap's data, which DXVK writes in place of its zeros.
		const auto wrapStart = std::chrono::steady_clock::now();
		BirthData birthData;
		if (!native && filled && !MakeBirthData(next, writer, birthData))
			throw failure("its birth's data could not be written");
		ExportRecipe recipe;
		recipe.lifetime = a_plan.lifetime;
		recipe.nativeOwned = a_plan.nativeOwned;
		recipe.framePlaced = a_plan.framePlaced;
		recipe.place = a_plan.nativeOwned ? &place : nullptr;
		recipe.uploaderWrites = nativeWrites;
		recipe.deferInitialize = native;
		recipe.layout = a_plan.layout;
		recipe.data = birthData.subresources.empty() ? nullptr : &birthData;
		MadeExport made;
		try {
			made = MakeExport(next, name, a_plan.d3d11, recipe);
			notePlaced();
		} catch (const std::exception& e) {
			throw failure(e.what());
		}
		const double wrapMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wrapStart).count();
		logger::info("[ORG] {}: prepared its version at {}x{}x{}{} on the revision lane ({:.3f} ms, {}{})", name, a_next[0], a_next[1], a_next[2],
			a_plan.nativeOwned ? " as an ORG texture with a native handle" : " with its D3D11 wrap and views", wrapMs,
			place.placed ? "born undefined at its place" : nativeWrites ? (filled ? "filled by the uploader" : "zeroed by the uploader") :
						   (native ? "born undefined" : (filled ? "filled by DXVK" : "zeroed by DXVK")),
			a_plan.framePlaced ? ", a frame placement candidate" : "");
		prepared.resource = std::move(made.graph);
		prepared.exported = std::move(made.exported);
		return prepared;
	}

	void Resource::AdoptPrepared(const PreparedVersion& a_prepared)
	{
		const auto& extent = a_prepared.extent;
		const auto fail = [&](std::string_view a_why) {
			RenderGraph::Fatal(name, fmt::format("its version at {}x{}x{} could not be adopted: {}", extent[0], extent[1], extent[2], a_why));
		};
		if (a_prepared.twin != static_cast<const void*>(this) || !a_prepared.resource)
			fail("it was prepared for another twin");
		std::unique_lock lock(RegisterMutex());
		if (!slot || a_prepared.slot != slot)
			fail("the twin has another slot since it was prepared");
		if (slot->CurrentResource() != std::static_pointer_cast<org::Resource>(a_prepared.resource))
			fail("its slot has not adopted the version");
		if (Exported() != (a_prepared.exported != nullptr))
			fail("it was prepared with another export");
		// The wrap and views were made on the revision lane (Prepare), so adoption only checks and moves pointers.
		winrt::com_ptr<ID3D11Resource> nextD3D11;
		winrt::com_ptr<ID3D11ShaderResourceView> nextSrv;
		winrt::com_ptr<ID3D11UnorderedAccessView> nextUav;
		winrt::com_ptr<ID3D11RenderTargetView> nextRtv;
		winrt::com_ptr<ID3D11DepthStencilView> nextDsv;
		if (a_prepared.exported) {
			const auto& exported = *a_prepared.exported;
			if (!exported.d3d11)
				fail("it was prepared without its D3D11 wrap");
			if (exported.layout != exportLayout)
				fail(fmt::format("it was prepared for layout {}, but the twin rests in layout {}", exported.layout, exportLayout));
			TextureShape shape{};
			if (!ShapeAt(extent, shape))
				fail("its shape class changed");
			nextD3D11 = exported.d3d11;
			nextSrv = exported.srv;
			nextUav = exported.uav;
			nextRtv = exported.rtv;
			nextDsv = exported.dsv;
		}
		// The old D3D11 side goes first, as in Reset. The slot's old version keeps its graph texture while frames hold it.
		srv = nullptr;
		uav = nullptr;
		rtv = nullptr;
		dsv = nullptr;
		d3d11 = nullptr;
		RenderGraph::ImageRegistry::Retire(graph.get());
		if (a_prepared.exported && graph)
			RenderGraphRuntime::Get().ReleaseAfterD3D11(std::move(graph));
		graph = a_prepared.resource;
		d3d11 = std::move(nextD3D11);
		srv = std::move(nextSrv);
		uav = std::move(nextUav);
		rtv = std::move(nextRtv);
		dsv = std::move(nextDsv);
		SetExtent(extent);
		if (a_prepared.exported) {
			const auto& exported = *a_prepared.exported;
			// A native-owned version may have moved since the lane made it (ORG's mover), so its handle follows first and
			// the entry goes under the image it has now.
			const std::uint64_t image = nativeOwned ? RenderGraph::Engine::Native::FollowGraphTexture(d3d11.get()) : exported.vkImage;
			if (!image)
				fail("its native handle is not over its ORG texture");
			// An import of the D3D11 texture finds this resource, and through it the slot.
			RenderGraph::ImageRegistry::Register(image, { graph, slot, std::make_shared<const org::TextureDescription>(exported.views),
															"GraphResources", name, RenderGraph::ImageRegistry::Kind::Made });
		}
		NameViews();
		logger::info("[ORG] {}: adopted its prepared version at {}x{}x{}", name, extent[0], extent[1], extent[2]);
	}

	Extent Texture2D::CurrentExtent() const
	{
		return { desc.Width, desc.Height, desc.ArraySize };
	}

	bool Texture2D::ShapeAt(const Extent& a_extent, TextureShape& a_out) const
	{
		auto next = TextureShape::Of(desc);
		next.width = a_extent[0];
		next.height = a_extent[1];
		next.depthOrArraySize = a_extent[2];
		next.array = options.array;
		// A version may change the slice count (ORG array-size versions), but not a cube's faces, nor whether its views are arrays.
		const bool arrayViewsChange = !options.array && (next.depthOrArraySize > 1) != (desc.ArraySize > 1);
		if (!next.depthOrArraySize || next.MipCount() != TextureShape::Of(desc).MipCount() || (next.IsCube() && next.depthOrArraySize != desc.ArraySize) ||
			arrayViewsChange)
			return false;
		a_out = next;
		return true;
	}

	void Texture2D::SetExtent(const Extent& a_extent)
	{
		desc.Width = a_extent[0];
		desc.Height = a_extent[1];
		desc.ArraySize = a_extent[2];
	}

	Extent Texture3D::CurrentExtent() const
	{
		return { desc.Width, desc.Height, desc.Depth };
	}

	bool Texture3D::ShapeAt(const Extent& a_extent, TextureShape& a_out) const
	{
		auto next = TextureShape::Of(desc);
		next.width = a_extent[0];
		next.height = a_extent[1];
		next.depthOrArraySize = a_extent[2];
		if (next.MipCount() != TextureShape::Of(desc).MipCount())
			return false;
		a_out = next;
		return true;
	}

	void Texture3D::SetExtent(const Extent& a_extent)
	{
		desc.Width = a_extent[0];
		desc.Height = a_extent[1];
		desc.Depth = a_extent[2];
	}

	void Resource::MakeTexture(const TextureShape& a_shape)
	{
		nativeOwned = DecideNativeOwned(options, a_shape, name);
		if (!GraphRuns(name))
			return;
		if (const char* why = WhyNotGraphTexture(a_shape, options.d3d11)) {
			Refuse(name, why);
			return;
		}
		try {
			if (options.d3d11 == Export::None) {
				graph = CreateGraphTexture(options.lifetime, a_shape, name, options.lifetime == Lifetime::Transient, options.aliasPool, false, options.versioned,
					options.contentAcrossRuns);
				return;
			}
			ExportRecipe recipe;
			recipe.lifetime = options.lifetime;
			recipe.nativeOwned = nativeOwned;
			recipe.framePlaced = FramePlacedExport();
			auto made = MakeExport(a_shape, name, options.d3d11, recipe);
			const auto& exported = *made.exported;
			graph = std::move(made.graph);
			d3d11 = exported.d3d11;
			srv = exported.srv;
			uav = exported.uav;
			rtv = exported.rtv;
			dsv = exported.dsv;
			exportLayout = exported.layout;
			// An import of the D3D11 texture finds this resource instead of importing it again. AdoptSlot adds the slot.
			RenderGraph::ImageRegistry::Register(exported.vkImage, { graph, nullptr, std::make_shared<const org::TextureDescription>(exported.views),
																	   "GraphResources", name, RenderGraph::ImageRegistry::Kind::Made });
			if (nativeOwned)
				logger::info("[ORG] {}: its versions are ORG textures with native handles over them{}", name,
					FramePlacedExport() ? ", candidates of the frame placement" : "");
			NameViews();
		} catch (const std::exception& e) {
			Reset();
			Refuse(name, e.what());
		}
	}

	void Resource::NameViews() const
	{
		if (srv)
			Util::SetResourceName(srv.get(), "%s SRV", name.c_str());
		if (uav)
			Util::SetResourceName(uav.get(), "%s UAV", name.c_str());
		if (rtv)
			Util::SetResourceName(rtv.get(), "%s RTV", name.c_str());
		if (dsv)
			Util::SetResourceName(dsv.get(), "%s DSV", name.c_str());
	}

#if !defined(CS_RELEASE_PROFILE)
	namespace
	{
		/**
		* @brief Logs an error for a plain texture of the screen's size, or a half or a quarter of it (Options::remadeOnResize). cs-test fails
		* a run that logs it. Textures no GPU work writes hold loaded pictures, whose size is their own, and a transient is made again with
		* its client.
		*/
		void CheckScreenSized(const D3D11_TEXTURE2D_DESC& a_desc, const std::string& a_name, const Options& a_options)
		{
			constexpr UINT kWritten = D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS;
			if (a_options.versioned || a_options.remadeOnResize || a_options.lifetime == Lifetime::Transient || !(a_desc.BindFlags & kWritten) ||
				!RenderGraph::Engine::GraphMode())
				return;
			namespace Vars = RenderGraph::Frame::Vars;
			for (const auto& variable : { Vars::DisplaySize(), Vars::RenderSize() }) {
				const auto size = Vars::Written(variable);
				// Fixed-size textures are mostly square, so a square screen says nothing.
				if (!size.width || !size.height || size.width == size.height)
					continue;
				for (const std::uint32_t divisor : { 1u, 2u, 4u }) {
					const bool down = a_desc.Width == size.width / divisor && a_desc.Height == size.height / divisor;
					const bool up = a_desc.Width == (size.width + divisor - 1) / divisor && a_desc.Height == (size.height + divisor - 1) / divisor;
					if (!down && !up)
						continue;
					logger::error("[ORG] graph resources: {} ({}x{}) has the size of {} over {} but is not declared on it, so it would keep it after a resize",
						a_name, a_desc.Width, a_desc.Height, variable.name, divisor);
					return;
				}
			}
		}
	}
#endif

	Texture2D::Texture2D(const D3D11_TEXTURE2D_DESC& a_desc, std::string a_name, Options a_options) :
		Resource(std::move(a_name), a_options), desc(a_desc)
	{
		auto join = std::exchange(options.joinSlot, nullptr);
		// A joined slot's image belongs to native's swap chain, which presents it.
		if (join)
			options.nativeOwned = false;
		if (join && !options.versioned)
			RenderGraph::Fatal("graph resources", fmt::format("{} joins a slot but is not versioned", name));
#if !defined(CS_RELEASE_PROFILE)
		CheckScreenSized(desc, name, options);
#endif
		Create();
		AdoptSlot(std::move(join));
	}

	void Texture2D::Create()
	{
		auto shape = TextureShape::Of(desc);
		shape.array = options.array;
		MakeTexture(shape);
	}

	bool Texture2D::Upload(std::span<const SubresourceData> a_subresources, UINT a_width, UINT a_height) const
	{
		const UINT width = a_width ? (std::min)(a_width, desc.Width) : desc.Width;
		const UINT height = a_height ? (std::min)(a_height, desc.Height) : desc.Height;
		return UploadTexture(graph, name, desc.Format, width, height, 1, TextureShape::Of(desc).MipCount(), desc.ArraySize, a_subresources);
	}

	Texture3D::Texture3D(const D3D11_TEXTURE3D_DESC& a_desc, std::string a_name, Options a_options) :
		Resource(std::move(a_name), a_options), desc(a_desc)
	{
		Create();
		AdoptSlot(nullptr);
	}

	void Texture3D::Create()
	{
		MakeTexture(TextureShape::Of(desc));
	}

	bool Texture3D::Upload(std::span<const SubresourceData> a_depthSlices) const
	{
		return UploadTexture(graph, name, desc.Format, desc.Width, desc.Height, desc.Depth, 1, 1, a_depthSlices);
	}

	StructuredBuffer::StructuredBuffer(const D3D11_BUFFER_DESC& a_desc, UINT a_count, std::string a_name, Options a_options) :
		Resource(std::move(a_name), a_options), count(a_count), stride(a_desc.StructureByteStride), bindFlags(a_desc.BindFlags)
	{
		if (!CheckBufferDesc(a_desc, name, options.d3d11))
			return;
		if (!a_count || !a_desc.StructureByteStride) {
			Refuse(name, fmt::format("a structured buffer needs elements and a stride ({} of {} bytes)", a_count, a_desc.StructureByteStride));
			return;
		}
		const bool unordered = (a_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
		try {
			auto buffer = org::Buffer::CreateUnmaterializedStructuredBuffer(ContentLifetimeOf(options.lifetime), a_count, a_desc.StructureByteStride, unordered);
			PlaceBuffer(*buffer, name, Aliasable());
			if (Exported()) {
				winrt::com_ptr<ID3D11Resource> wrapped;
				const bool viewed = Export(*buffer, a_count, wrapped, srv, uav);
				d3d11 = std::move(wrapped);
				graph = buffer;
				if (!d3d11 || !viewed) {
					Reset();
					Refuse(name, !d3d11 ? "D3D11 did not wrap the buffer" : "D3D11 refused a view of the exported buffer");
					return;
				}
				NameViews();
			} else {
				graph = buffer;
			}
			// Passes declare the slot, so a new element count is a new version, not a new resource.
			if (options.versioned && !Aliasable())
				bufferSlot = org::VersionedBuffer::Create(std::move(buffer));
		} catch (const std::exception& e) {
			Reset();
			Refuse(name, e.what());
		}
	}

	bool StructuredBuffer::Export(org::Resource& a_buffer, UINT a_count, winrt::com_ptr<ID3D11Resource>& a_d3d11, winrt::com_ptr<ID3D11ShaderResourceView>& a_srv,
		winrt::com_ptr<ID3D11UnorderedAccessView>& a_uav) const
	{
		D3D11_BUFFER_DESC wrapDesc{};
		wrapDesc.ByteWidth = a_count * stride;
		wrapDesc.Usage = D3D11_USAGE_DEFAULT;
		wrapDesc.BindFlags = bindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		wrapDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		wrapDesc.StructureByteStride = stride;
		auto wrapped = RenderGraphRuntime::Get().WrapBuffer(a_buffer, wrapDesc);
		a_d3d11.copy_from(wrapped.get());
		if (!wrapped)
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.NumElements = a_count;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = a_count;
		auto* device = globals::d3d::device;
		if (Has(options.d3d11, Export::SRV) && FAILED(device->CreateShaderResourceView(wrapped.get(), &srvDesc, a_srv.put())))
			return false;
		if (Has(options.d3d11, Export::UAV) && FAILED(device->CreateUnorderedAccessView(wrapped.get(), &uavDesc, a_uav.put())))
			return false;
		return true;
	}

	void StructuredBuffer::AdoptVersion(const std::shared_ptr<const org::BufferVersion>& a_version, UINT a_count)
	{
		const auto fail = [&](std::string_view a_why) {
			RenderGraph::Fatal(name, fmt::format("its version of {} elements could not be adopted: {}", a_count, a_why));
		};
		std::unique_lock lock(RegisterMutex());
		if (!bufferSlot || !a_version || !a_version->buffer)
			fail("it has no slot, or the version no buffer");
		if (bufferSlot->Current() != a_version)
			fail("its slot has not adopted the version");
		winrt::com_ptr<ID3D11Resource> nextD3D11;
		winrt::com_ptr<ID3D11ShaderResourceView> nextSrv;
		winrt::com_ptr<ID3D11UnorderedAccessView> nextUav;
		if (Exported() && !Export(*a_version->buffer, a_count, nextD3D11, nextSrv, nextUav))
			fail("D3D11 did not wrap it or refused a view");
		// The old D3D11 side goes first, as in Reset. The slot's old version keeps its buffer while frames hold it.
		srv = nullptr;
		uav = nullptr;
		d3d11 = nullptr;
		if (Exported() && graph)
			RenderGraphRuntime::Get().ReleaseAfterD3D11(std::move(graph));
		graph = a_version->buffer;
		d3d11 = std::move(nextD3D11);
		srv = std::move(nextSrv);
		uav = std::move(nextUav);
		count = a_count;
		if (Exported())
			NameViews();
		logger::info("[ORG] {}: adopted its version of {} elements", name, a_count);
	}

	Buffer::Buffer(const D3D11_BUFFER_DESC& a_desc, std::string a_name, Options a_options) :
		Resource(std::move(a_name), a_options)
	{
		if (!CheckBufferDesc(a_desc, name, options.d3d11))
			return;
		const bool unordered = (a_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
		try {
			auto buffer = org::Buffer::CreateSharedUnmaterialized(ContentLifetimeOf(options.lifetime), rhi::HeapType::DeviceLocal, a_desc.ByteWidth, unordered);
			PlaceBuffer(*buffer, name, Aliasable());
			if (Exported()) {
				D3D11_BUFFER_DESC wrapDesc = a_desc;
				wrapDesc.BindFlags &= D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				d3d11.copy_from(RenderGraphRuntime::Get().WrapBuffer(*buffer, wrapDesc).get());
				graph = std::move(buffer);
				if (!d3d11) {
					Reset();
					Refuse(name, "D3D11 did not wrap the buffer");
				}
				return;
			}
			graph = std::move(buffer);
		} catch (const std::exception& e) {
			Reset();
			Refuse(name, e.what());
		}
	}

	bool Buffer::CreateSRV(const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc)
	{
		srv = nullptr;
		if (!d3d11 || FAILED(globals::d3d::device->CreateShaderResourceView(d3d11.get(), &a_desc, srv.put())))
			return false;
		NameViews();
		return true;
	}

	bool Buffer::CreateUAV(const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc)
	{
		uav = nullptr;
		if (!d3d11 || FAILED(globals::d3d::device->CreateUnorderedAccessView(d3d11.get(), &a_desc, uav.put())))
			return false;
		NameViews();
		return true;
	}
}

