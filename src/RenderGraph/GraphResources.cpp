#include "RenderGraph/GraphResources.h"
#include "Snapshot/Holders.h"

#include "Globals.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxgiFormats.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/MemoryWait.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/NativeInterop.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/TextureShape.h"
#include "Utils/D3D.h"

#include <ORGModuleServices/Passes/PassResource.h>
#include <ORGModuleServices/TexelEncoding.h>
#include <ORGModuleServices/VersionedTextureGrowth.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/PassBuilders.h>
#include <Render/RenderGraph/FramePlacement.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/Runtime/IUploadService.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Resources/PixelBuffer.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>

#include <algorithm>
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

	/** @brief What adoption needs of an exported version: the handle over its ORG texture and the handle's views. */
	struct PreparedExport
	{
		// A twin's first version moves these in at once, a later one at adoption.
		winrt::com_ptr<ID3D11Resource> d3d11;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		winrt::com_ptr<ID3D11RenderTargetView> rtv;
		winrt::com_ptr<ID3D11DepthStencilView> dsv;
	};

	namespace
	{
		constexpr rhi::ContentLifetime ContentLifetimeOf(Lifetime a_lifetime) noexcept
		{
			if (a_lifetime == Lifetime::History)
				return rhi::ContentLifetime::History;
			return a_lifetime == Lifetime::Persistent ? rhi::ContentLifetime::Persistent : rhi::ContentLifetime::Transient;
		}

		/** @brief Nothing can be drawn in place of a resource that could not be made, so it stops the game. */
		[[noreturn]] void Refuse(const std::string& a_name, std::string_view a_why)
		{
			RenderGraph::Fatal("graph resources", fmt::format("{} could not be made: {}", a_name, a_why));
		}

		/** @brief Resources are made after the runtime started. */
		void RequireGraph(const std::string& a_name)
		{
			if (!RenderGraphRuntime::Get().IsActive())
				RenderGraph::Fatal("graph resources", fmt::format("{} was asked for while the render graph does not run", a_name));
		}

		// As the engine's shadow maps have (DepthStencilData's eight DSVs).
		constexpr UINT kMaxDepthSlices = 8;

		struct Formats
		{
			DXGI_FORMAT image = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT srv = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;  // depth textures only
		};

		/** @brief A depth image is made in its depth view format. All unknown for a depth texture that is not in a typeless depth format. */
		Formats FormatsOf(const TextureShape& a_shape)
		{
			if (!a_shape.IsDepth())
				return { a_shape.format, a_shape.format, DXGI_FORMAT_UNKNOWN };
			const auto depth = RenderGraph::DxgiFormats::DepthFormatsOf(a_shape.format);
			return { depth.dsv, depth.srv, depth.dsv };
		}

		/** @brief An SRV, and every other view the bind flags name, in the image's format. */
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

		/** @brief Where the frame placement has room planned for a version. */
		struct Place
		{
			std::shared_ptr<const org::FramePlacementVersion> placement;
			std::uint64_t slot = 0;  // IVersionedResource::SlotID
			bool placed = false;     // in the placement's memory, so nothing may write it outside the graphs
		};

		/** @brief A graph-only texture. a_ownMemory makes an aliasable one now too: a version that only ORG's frame placement moves into
		*  shared memory. */
		std::shared_ptr<org::Resource> CreateGraphTexture(Lifetime a_lifetime, const TextureShape& a_shape, const std::string& a_name, bool a_aliasable,
			bool a_concurrent = false, bool a_ownMemory = false, bool a_acrossRuns = false,
			Place* a_place = nullptr)
		{
			auto desc = RenderGraph::DescribeTexture(ContentLifetimeOf(a_lifetime), a_shape, ViewsOf(a_shape), RenderGraph::ImageEntries::PerSliceAndMip);
			desc.allowAlias = a_aliasable;
			// The uploader zero-fills a version on its copy queue.
			if (a_concurrent)
				desc.queueSharing = rhi::QueueSharing::Concurrent;
			if (a_place && a_place->placement && a_aliasable && a_ownMemory) {
				// The layout was planned for a version that the uploader may have written, and concurrent sharing can change a texture's size.
				for (const bool concurrent : { false, true }) {
					auto placedDesc = desc;
					placedDesc.queueSharing = concurrent ? rhi::QueueSharing::Concurrent : rhi::QueueSharing::Exclusive;
					auto texture = org::PixelBuffer::CreateSharedUnmaterialized(placedDesc);
					texture->SetName(a_name);
					if (a_acrossRuns)
						texture->SetContentAcrossRuns(true);
					if (RenderGraph::WithMemory(a_name, RenderGraph::MemoryNeed::Must, [&] { return org::MaterializeAtPlacement(*a_place->placement, a_place->slot, *texture); })) {
						a_place->placed = true;
						return texture;
					}
				}
			}
			auto texture = a_aliasable && !a_ownMemory ? org::PixelBuffer::CreateSharedUnmaterialized(desc) :
			                                             RenderGraph::WithMemory(a_name, RenderGraph::MemoryNeed::Must, [&] { return org::PixelBuffer::CreateShared(desc); });
			texture->SetName(a_name);
			// Frame placement reads it when it places the version.
			if (a_acrossRuns)
				texture->SetContentAcrossRuns(true);
			return texture;
		}

		/** @brief Null when the graph can make a twin texture of a_shape. */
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

		/** @brief Views of the whole exported texture, false when D3D11 refuses one. */
		bool CreateTextureViews(const TextureShape& a_shape, Export a_views, PreparedExport& a_exported)
		{
			auto* device = globals::d3d::device;
			auto* texture = a_exported.d3d11.get();
			const bool depth = a_shape.IsDepth();
			// A typeless depth texture cannot default to its views' formats.
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
			if (depth) {
				const auto formats = FormatsOf(a_shape);
				const UINT slices = a_shape.Slices();
				srvDesc.Format = formats.srv;
				dsvDesc.Format = formats.dsv;
				if (slices > 1) {
					srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
					srvDesc.Texture2DArray = { .MipLevels = static_cast<UINT>(-1), .ArraySize = slices };
					dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
					dsvDesc.Texture2DArray = { .ArraySize = slices };
				} else {
					srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					srvDesc.Texture2D.MipLevels = static_cast<UINT>(-1);
					dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
				}
			}
			if (Has(a_views, Export::SRV) && FAILED(device->CreateShaderResourceView(texture, depth ? &srvDesc : nullptr, a_exported.srv.put())))
				return false;
			if (depth)
				return !Has(a_views, Export::DSV) || SUCCEEDED(device->CreateDepthStencilView(texture, &dsvDesc, a_exported.dsv.put()));
			if (Has(a_views, Export::DSV))
				return false;
			if (Has(a_views, Export::UAV) && FAILED(device->CreateUnorderedAccessView(texture, nullptr, a_exported.uav.put())))
				return false;
			return !Has(a_views, Export::RTV) || SUCCEEDED(device->CreateRenderTargetView(texture, nullptr, a_exported.rtv.put()));
		}

		void PlaceBuffer(org::Buffer& a_buffer, const std::string& a_name, bool a_aliasable)
		{
			a_buffer.SetName(a_name);
			if (a_aliasable)
				a_buffer.SetAllowAlias(true);
			else
				a_buffer.Materialize();
		}

		void CheckBufferDesc(const D3D11_BUFFER_DESC& a_desc, const std::string& a_name, Export a_export)
		{
			RequireGraph(a_name);
			if (a_desc.Usage != D3D11_USAGE_DEFAULT || a_desc.CPUAccessFlags || !a_desc.ByteWidth)
				Refuse(a_name, "graph buffers are DEFAULT usage, without CPU access, and not empty");
			if (a_export != Export::None)
				Refuse(a_name, "graph buffers have no D3D11 export");
		}

		/** @brief Hands a texture's first contents to the graph's upload service. */
		void UploadTexture(const std::shared_ptr<org::Resource>& a_texture, const std::string& a_name, DXGI_FORMAT a_format, UINT a_width,
			UINT a_height, UINT a_depth, UINT a_mips, UINT a_arraySize, std::span<const SubresourceData> a_subresources)
		{
			const auto refuse = [&](std::string_view a_why) {
				RenderGraph::Fatal("graph resources", fmt::format("{}'s contents could not be uploaded: {}", a_name, a_why));
			};
			auto* host = RenderGraphRuntime::Get().Host();
			if (!a_texture || a_subresources.empty() || !host)
				refuse(!a_texture ? "the texture was not created" : a_subresources.empty() ? "no contents" :
																							 "the render graph is not running");
			const auto& uploads = org::host::GetRuntime(*host).Uploads();
			if (!uploads)
				refuse("the graph has no upload service");
			std::vector<rhi::helpers::SubresourceData> sources;
			sources.reserve(a_subresources.size());
			for (const auto& subresource : a_subresources)
				sources.push_back({ subresource.data, subresource.rowPitch, subresource.slicePitch });
			try {
				uploads->UploadTextureSubresources(org::runtime::UploadTarget::FromShared(a_texture), rhi::helpers::ToRHI(a_format), a_width, a_height,
					a_depth, a_mips, a_arraySize, sources.data(), static_cast<std::uint32_t>(sources.size()), __FILE__, __LINE__);
			} catch (const std::exception& e) {
				refuse(e.what());
			}
		}

		struct ExportRecipe
		{
			Lifetime lifetime{};
			bool framePlaced = false;  // Resource::FramePlacedExport
			Place* place = nullptr;
			bool uploaderWrites = false;   // on its copy queue, so the image is concurrent
			bool deferInitialize = false;  // the wrap does no GPU work, and the image starts Undefined
		};

		struct MadeExport
		{
			std::shared_ptr<org::GloballyIndexedResource> graph;
			std::shared_ptr<PreparedExport> exported;
		};

		/**
		* @brief An exported texture's version: an ORG texture, a native handle over it and the handle's views. The twin registers it
		* (RegisterExport). Throws when a step fails. Any thread with deferInitialize, else the render thread.
		*/
		MadeExport MakeExport(const TextureShape& a_shape, const std::string& a_name, Export a_views, const ExportRecipe& a_recipe)
		{
			using WrapFlags = RenderGraph::Engine::Native::WrapFlags;
			if (std::string why; !RenderGraph::Engine::Native::CanWrapGraphTexture(a_shape.format, a_shape.bindFlags, why))
				throw std::runtime_error(why);
			// A frame placement candidate is marked aliasable, and only the frame placement moves it.
			auto texture = std::dynamic_pointer_cast<org::PixelBuffer>(
				CreateGraphTexture(a_recipe.lifetime, a_shape, a_name, a_recipe.framePlaced, a_recipe.uploaderWrites, true, false, a_recipe.place));
			if (!texture)
				throw std::runtime_error("its ORG texture could not be made");
			// A defrag move would leave kept graph recordings naming the old image's state, so exported textures stay where they are.
			(void)RenderGraph::Relocation::PinnedResource(*texture);
			auto exported = std::make_shared<PreparedExport>();
			NativeResourceInfo wrapped{};
			exported->d3d11 = RenderGraph::Engine::Native::WrapGraphTexture(texture, RenderGraph::WrapOf(a_shape), wrapped, a_name.c_str(),
				a_recipe.deferInitialize ? WrapFlags::DeferInitialize : WrapFlags::None);
			if (!exported->d3d11)
				throw std::runtime_error("the native device did not wrap its ORG texture");
			const bool typed = a_shape.Is3D() ? static_cast<bool>(exported->d3d11.try_as<ID3D11Texture3D>()) :
			                                    static_cast<bool>(exported->d3d11.try_as<ID3D11Texture2D>());
			if (!typed || !CreateTextureViews(a_shape, a_views, *exported))
				throw std::runtime_error("D3D11 refused a view of the exported texture");
			return { std::move(texture), std::move(exported) };
		}

		/** @brief Makes an import of an export's D3D11 texture find a_graph, and through it a_slot. False when a_d3d11 is no handle over an ORG
		*  texture. Render thread. */
		bool RegisterExport(const std::shared_ptr<org::Resource>& a_graph, const std::shared_ptr<org::VersionedTexture>& a_slot, ID3D11Resource* a_d3d11,
			const std::string& a_name)
		{
			// The frame placement may have moved the version since it was made, so the handle follows first.
			const auto image = RenderGraph::Engine::Native::FollowGraphTexture(a_d3d11);
			const auto* texture = dynamic_cast<const org::PixelBuffer*>(a_graph.get());
			if (!image || !texture)
				return false;
			RenderGraph::ImageRegistry::Register(image, { a_graph, a_slot, std::make_shared<const org::TextureDescription>(texture->GetDescription()),
															"GraphResources", a_name, RenderGraph::ImageRegistry::Kind::Made });
			return true;
		}

		/** @brief Held shared by Register, on the build thread too, while adoption replaces a twin's resource on the render thread. */
		std::shared_mutex& RegisterMutex()
		{
			static std::shared_mutex s_mutex;
			return s_mutex;
		}

		/** @brief Every live twin, in the order they were made. Twins come and go on the render thread; the mutex is for other readers. */
		struct TwinList
		{
			struct Entry
			{
				Resource* twin = nullptr;
				std::uint64_t slot = 0;  // of its texture versions, 0 for none
				bool texture = false;    // made and whole
			};
			std::mutex mutex;
			std::vector<Entry> twins;
		};

		TwinList& Twins()
		{
			// Never destroyed: twins are destroyed during static destruction too.
			static auto* twins = new TwinList;
			return *twins;
		}

		[[maybe_unused]] const bool g_twinHolders = ::Snapshot::Holders::Register({ .name = "GraphResources.Twins", .bound = ::Snapshot::Holders::Bound::Process, .side = ::Snapshot::Holders::Side::Any, .count = [] {
																					   auto& twins = Twins();
																					   std::scoped_lock lock(twins.mutex);
																					   return ::Snapshot::Holders::Count{ .items = twins.twins.size() };
																				   },
			.limit = "one per feature texture or buffer; rebuilt on a resize or settings change",
			.holds = "a feature's graph twin of its resource (Transient, History or Persistent)" });

		void NoteTwin(const Resource& a_twin, std::uint64_t a_slot, bool a_texture)
		{
			auto& list = Twins();
			const std::lock_guard lock(list.mutex);
			const auto found = std::ranges::find_if(list.twins, [&](const TwinList::Entry& a_entry) { return a_entry.twin == &a_twin; });
			if (found == list.twins.end())
				return;
			found->slot = a_slot;
			found->texture = a_texture;
		}
	}

	Resource::Resource(std::string a_name, Options a_options) :
		name(std::move(a_name)), options(std::move(a_options))
	{
		auto& list = Twins();
		const std::lock_guard lock(list.mutex);
		list.twins.push_back({ this });
	}

	Resource::~Resource()
	{
		{
			auto& list = Twins();
			const std::lock_guard lock(list.mutex);
			std::erase_if(list.twins, [&](const TwinList::Entry& a_entry) { return a_entry.twin == this; });
		}
		Reset();
	}

	std::set<std::string, std::less<>> TransientNames()
	{
		auto& list = Twins();
		const std::lock_guard lock(list.mutex);
		std::set<std::string, std::less<>> names;
		for (const auto& entry : list.twins)
			if (entry.twin->Aliasable() || entry.twin->FramePlaceable())
				names.insert(entry.twin->Name());
		return names;
	}

	Resource* FindBySlot(std::uint64_t a_slotID)
	{
		auto& list = Twins();
		const std::lock_guard lock(list.mutex);
		const auto found = std::ranges::find(list.twins, a_slotID, &TwinList::Entry::slot);
		return found != list.twins.end() ? found->twin : nullptr;
	}

	std::map<std::string, const Resource*> LiveTextures()
	{
		auto& list = Twins();
		const std::lock_guard lock(list.mutex);
		std::map<std::string, const Resource*> byName;
		for (const auto& entry : list.twins)
			if (entry.texture)
				byName[entry.twin->Name()] = entry.twin;
		return byName;
	}

	void Resource::AdoptSlot(std::shared_ptr<org::VersionedTexture> a_join)
	{
		if (!graph)
			return;
		auto image = std::dynamic_pointer_cast<org::GloballyIndexedResource>(graph);
		if (options.versioned && !Aliasable() && image) {
			const auto fail = [&](std::string_view a_why) {
				RenderGraph::Fatal("graph resources", fmt::format("{} could not {} its slot: {}", name, a_join ? "join" : "make", a_why));
			};
			try {
				if (a_join) {
					// A new slice count needs graphs built for it, which only a revision switches in. A join publishes at once.
					const auto previous = a_join->CurrentResource();
					if (!previous || previous->GetArraySize() != image->GetArraySize())
						fail(fmt::format("{} slices, not the slot's {}", image->GetArraySize(), previous ? previous->GetArraySize() : 0u));
					const RenderGraph::Frame::Boundary::Caller caller("twin");
					a_join->PublishImage(std::move(image));
					slot = std::move(a_join);
				} else {
					slot = org::VersionedTexture::CreateImage(std::move(image));
				}
			} catch (const std::exception& e) {
				fail(e.what());
			}
			// An import of the export returns the slot, which passes follow across versions.
			RenderGraph::ImageRegistry::SetSlot(graph.get(), slot);
		}
		NoteTwin(*this, slot ? slot->SlotID() : 0, true);
	}

	Resource::operator org::services::passes::PassResource() const
	{
		using org::services::passes::PassResource;
		return (slot ? PassResource(slot) : bufferSlot ? PassResource(bufferSlot) :
														 PassResource(graph))
		    .Named(name);
	}

	void Resource::Register(org::RenderGraph& a_graph) const
	{
		std::shared_lock lock(RegisterMutex());
		GraphResources::Register(a_graph, name, slot, bufferSlot, graph);
	}

	void Register(org::RenderGraph& a_graph, const std::string& a_name, const std::shared_ptr<org::VersionedTexture>& a_slot,
		const std::shared_ptr<org::VersionedBuffer>& a_buffer, const std::shared_ptr<org::Resource>& a_resource)
	{
		const org::ResourceIdentifier id(a_name);
		if (a_slot || a_buffer) {
			// PublishedResources may have registered the same slot already. Another resolver under the id is two resources with one name.
			const org::IResourceResolver* mine = a_slot ? static_cast<const org::IResourceResolver*>(a_slot.get()) :
			                                              static_cast<const org::IResourceResolver*>(a_buffer.get());
			if (const auto found = a_graph._resolverMap.find(id); found != a_graph._resolverMap.end()) {
				if (found->second.get() != mine)
					RenderGraph::Fatal(fmt::format("registering {} with a graph", a_name), "another resolver is registered under its id");
				return;
			}
			if (a_slot)
				a_graph.RegisterResolver(id, a_slot);
			else
				a_graph.RegisterResolver(id, a_buffer);
			return;
		}
		if (!a_resource)
			return;
		if (a_graph._resolverMap.contains(id))
			RenderGraph::Fatal(fmt::format("registering {} with a graph", a_name), "a versioned slot is registered under its id");
		// The same twin from two clients is one registration.
		if (const auto registered = a_graph.RegisteredResource(id)) {
			if (registered != a_resource)
				RenderGraph::Fatal(fmt::format("registering {} with a graph", a_name), fmt::format("{} is registered under its id", registered->GetName()));
			return;
		}
		a_graph.RegisterResource(id, a_resource);
	}

	void Resource::ReleaseTexture()
	{
		// Nothing of D3D11 may outlive the memory it views.
		const bool exported = d3d11 != nullptr;
		TakeExport({});
		RenderGraph::ImageRegistry::Retire(graph.get());
		if (exported && graph)
			RenderGraphRuntime::Get().ReleaseAfterGpu(std::move(graph));
		graph.reset();
	}

	void Resource::TakeExport(const PreparedExport& a_export)
	{
		srv = a_export.srv;
		uav = a_export.uav;
		rtv = a_export.rtv;
		dsv = a_export.dsv;
		d3d11 = a_export.d3d11;
	}

	void Resource::Reset()
	{
		ReleaseTexture();
		if (slot)
			NoteTwin(*this, 0, true);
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
		const char* cause = NotPreparableCause(a_next, shape);
		return cause ? std::optional<std::string>(cause) : std::nullopt;
	}

	/** @brief What Prepare reads of a twin, copied on the render thread. */
	struct PreparePlan
	{
		std::shared_ptr<org::VersionedTexture> slot;
		std::string name;
		TextureShape shape{};
		bool exported = false;
		Export d3d11 = Export::None;
		Lifetime lifetime = Lifetime::Transient;
		RenderGraph::Frame::Birth birth;
		Extent extent{};
		bool framePlaced = false;
		bool acrossRuns = false;
		std::shared_ptr<const org::FramePlacementVersion> placement;
		std::weak_ptr<org::Resource> slotsOf;  // the version whose descriptor slots it takes, if any
	};

	namespace
	{
		/** @brief Whether the revision lane can write a version of a_shape. */
		bool BirthWritable(const TextureShape& a_shape)
		{
			return !a_shape.IsDepth() && a_shape.samples <= 1;
		}
	}

	RenderGraph::Frame::Birth Resource::BirthOf() const
	{
		TextureShape shape{};
		{
			std::shared_lock lock(RegisterMutex());
			if (!ShapeAt(CurrentExtent(), shape))
				return options.birth.Resolved(false, false);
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
		if (!org::services::EncodedTexelBytes(rhi::helpers::ToRHI(shape.format)))
			return fmt::format("format {} has no texel encoding for a Value birth", static_cast<int>(shape.format));
		return std::nullopt;
	}

	std::shared_ptr<const PreparePlan> Resource::PlanPrepare(const Extent& a_next, std::shared_ptr<const org::FramePlacementVersion> a_placement,
		bool a_keepSlots) const
	{
		auto plan = std::make_shared<PreparePlan>();
		// The lock is held briefly and never while memory is made.
		std::shared_lock lock(RegisterMutex());
		if (NotPreparableCause(a_next, plan->shape))
			return nullptr;
		plan->slot = slot;
		plan->name = name;
		plan->exported = Exported();
		plan->d3d11 = options.d3d11;
		plan->lifetime = options.lifetime;
		plan->birth = options.birth;
		plan->extent = a_next;
		plan->framePlaced = FramePlacedExport();
		plan->acrossRuns = ContentAcrossRuns();
		plan->placement = std::move(a_placement);
		if (a_keepSlots)
			plan->slotsOf = slot->CurrentResource();
		return plan;
	}

	org::services::TextureVersionRequest Resource::Prepare(const PreparePlan& a_plan)
	{
		ZoneScopedN("CS.Frame.Revision.Prepare");
		const auto& name = a_plan.name;
		const auto& a_next = a_plan.extent;
		using org::services::TextureContents;
		org::services::TextureVersionRequest request;
		request.slot = a_plan.slot;
		request.extent = { a_next[0], a_next[1], a_next[2] };
		const auto failure = [&](std::string_view a_why) {
			return std::runtime_error(fmt::format("{}: no version at {}x{}x{}: {}", name, a_next[0], a_next[1], a_next[2], a_why));
		};
		const TextureShape& next = a_plan.shape;
		// The birth is made before the revision is ready: the uploader writes the version on its copy queue. An exported
		// Undefined one is zeroed too, for the D3D11 readers that bind it.
		using BirthKind = RenderGraph::Frame::Birth::Kind;
		const bool writable = BirthWritable(next);
		const auto birth = a_plan.birth.Resolved(a_plan.lifetime == Lifetime::History, writable);
		if (birth.Writes() && !writable)
			throw failure("a depth or multisampled texture is born Undefined");
		const bool uploaderWrites = a_plan.exported && writable;
		const bool filled = birth.GetKind() == BirthKind::Value;
		if (filled) {
			request.contents = TextureContents::Value;
			request.value = birth.GetValue();
			request.valueFormat = rhi::helpers::ToRHI(next.format);
			request.fill = org::services::ValueFillWriter(request.valueFormat, birth.GetValue());
			if (!request.fill)
				throw failure("its birth has no texel encoding in its format");
		} else if (birth.Writes() || uploaderWrites) {
			request.contents = TextureContents::Zero;
		}
		Place place{ a_plan.placement, a_plan.slot ? a_plan.slot->SlotID() : 0 };
		// The driver workaround (OpenRenderGraph/DriverWorkarounds.h): the version's views get the slots of the one it replaces.
		const auto replaced = a_plan.slotsOf.lock();
		const org::ScopedSlotKeeping keeping(replaced.get());
		// A version at a place shares its memory with what runs now. The frame writes it before any read, or it would not have been placed.
		const auto notePlaced = [&] {
			if (place.placed)
				request.contents = TextureContents::Undefined;
		};
		if (!a_plan.exported) {
			try {
				request.image = std::dynamic_pointer_cast<org::GloballyIndexedResource>(
					CreateGraphTexture(a_plan.lifetime, next, name, a_plan.lifetime == Lifetime::Transient, request.contents != TextureContents::Undefined, true,
						a_plan.acrossRuns, &place));
				notePlaced();
			} catch (const std::exception& e) {
				throw failure(e.what());
			}
			if (!request.image)
				throw failure("the graph texture could not be made");
			return request;
		}
		// On the lane, so adoption only moves pointers.
		const auto wrapStart = std::chrono::steady_clock::now();
		ExportRecipe recipe;
		recipe.lifetime = a_plan.lifetime;
		recipe.framePlaced = a_plan.framePlaced;
		recipe.place = &place;
		recipe.uploaderWrites = uploaderWrites;
		recipe.deferInitialize = true;
		MadeExport made;
		try {
			made = MakeExport(next, name, a_plan.d3d11, recipe);
			notePlaced();
		} catch (const std::exception& e) {
			throw failure(e.what());
		}
		const double wrapMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wrapStart).count();
		logger::info("[ORG] {}: prepared its version at {}x{}x{} with its D3D11 handle and views on the revision lane ({:.3f} ms, {}{})", name, a_next[0], a_next[1], a_next[2],
			wrapMs, place.placed ? "born undefined at its place" : uploaderWrites ? (filled ? "filled by the uploader" : "zeroed by the uploader") :
																					"born undefined",
			a_plan.framePlaced ? ", a frame placement candidate" : "");
		request.image = std::move(made.graph);
		request.owner = std::move(made.exported);
		return request;
	}

	void Resource::AdoptPrepared(const org::services::TextureVersionRequest& a_request)
	{
		const Extent extent{ a_request.extent.width, a_request.extent.height, a_request.extent.depth };
		const auto exported = std::static_pointer_cast<const PreparedExport>(a_request.owner);
		const auto fail = [&](std::string_view a_why) {
			RenderGraph::Fatal(name, fmt::format("its version at {}x{}x{} could not be adopted: {}", extent[0], extent[1], extent[2], a_why));
		};
		if (!a_request.image)
			fail("it was not made");
		std::unique_lock lock(RegisterMutex());
		if (!slot || a_request.slot != slot)
			fail("it was prepared for another twin, or the twin has another slot since");
		if (slot->CurrentResource() != std::static_pointer_cast<org::Resource>(a_request.image))
			fail("its slot has not adopted the version");
		if (Exported() != (exported != nullptr))
			fail("it was prepared with another export");
		if (exported) {
			if (!exported->d3d11)
				fail("it was prepared without its D3D11 handle");
			TextureShape shape{};
			if (!ShapeAt(extent, shape))
				fail("its shape class changed");
		}
		// The slot's old version keeps its graph texture while frames hold it.
		ReleaseTexture();
		graph = a_request.image;
		SetExtent(extent);
		if (exported) {
			TakeExport(*exported);
			if (!RegisterExport(graph, slot, d3d11.get(), name))
				fail("its native handle is not over its ORG texture");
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
		// A version may change the slice count, but not a cube's faces, nor whether its views are arrays.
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
		RequireGraph(name);
		if (const char* why = WhyNotGraphTexture(a_shape, options.d3d11))
			Refuse(name, why);
		try {
			if (options.d3d11 == Export::None) {
				graph = CreateGraphTexture(options.lifetime, a_shape, name, options.lifetime == Lifetime::Transient, false, options.versioned,
					options.contentAcrossRuns);
				return;
			}
			auto made = MakeExport(a_shape, name, options.d3d11, { .lifetime = options.lifetime, .framePlaced = FramePlacedExport() });
			graph = std::move(made.graph);
			TakeExport(*made.exported);
			// AdoptSlot adds the slot.
			if (!RegisterExport(graph, nullptr, d3d11.get(), name))
				throw std::runtime_error("its native handle is not over its ORG texture");
			NameViews();
		} catch (const std::exception& e) {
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
		/** @brief Logs an error for a plain texture of the screen's size or a half or quarter of it. Textures no
		*  GPU work writes hold loaded pictures, and a transient is made again with its client. */
		void CheckScreenSized(const D3D11_TEXTURE2D_DESC& a_desc, const std::string& a_name, const Options& a_options)
		{
			constexpr UINT kWritten = D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS;
			if (a_options.versioned || a_options.remadeOnResize || a_options.lifetime == Lifetime::Transient || !(a_desc.BindFlags & kWritten))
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
						a_name, a_desc.Width, a_desc.Height, Vars::Store().Name(variable.index), divisor);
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

	void Texture2D::Upload(std::span<const SubresourceData> a_subresources, UINT a_width, UINT a_height) const
	{
		const UINT width = a_width ? (std::min)(a_width, desc.Width) : desc.Width;
		const UINT height = a_height ? (std::min)(a_height, desc.Height) : desc.Height;
		UploadTexture(graph, name, desc.Format, width, height, 1, TextureShape::Of(desc).MipCount(), desc.ArraySize, a_subresources);
	}

	void Texture2D::UploadZeros() const
	{
		const auto format = rhi::helpers::ToRHI(desc.Format);
		const UINT blockBytes = rhi::helpers::BytesPerBlock(format);
		const UINT blockEdge = rhi::helpers::IsBlockCompressed(format) ? 4u : 1u;
		const auto blocks = [&](UINT a_texels) { return ((std::max)(a_texels, 1u) + blockEdge - 1) / blockEdge; };
		const std::vector<std::byte> zeros(static_cast<std::size_t>(blocks(desc.Width)) * blocks(desc.Height) * blockBytes);
		std::vector<SubresourceData> subresources;
		for (UINT slice = 0; slice < desc.ArraySize; ++slice) {
			for (UINT mip = 0; mip < TextureShape::Of(desc).MipCount(); ++mip) {
				const UINT rowPitch = blocks(desc.Width >> mip) * blockBytes;
				subresources.push_back({ zeros.data(), rowPitch, rowPitch * blocks(desc.Height >> mip) });
			}
		}
		Upload(subresources);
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

	void Texture3D::Upload(std::span<const SubresourceData> a_depthSlices) const
	{
		// The upload service counts mip 0's depth slices in every mip, so a smaller mip's missing ones stay empty.
		std::vector<SubresourceData> slices;
		UINT mips = 0;
		for (std::size_t given = 0; given < a_depthSlices.size(); ++mips) {
			const auto depth = (std::min)(static_cast<std::size_t>((std::max)(desc.Depth >> mips, 1u)), a_depthSlices.size() - given);
			slices.resize(static_cast<std::size_t>(mips) * desc.Depth);
			slices.insert(slices.end(), a_depthSlices.begin() + given, a_depthSlices.begin() + given + depth);
			given += depth;
		}
		UploadTexture(graph, name, desc.Format, desc.Width, desc.Height, desc.Depth, mips, 1, slices);
	}

	StructuredBuffer::StructuredBuffer(const D3D11_BUFFER_DESC& a_desc, UINT a_count, std::string a_name, Options a_options) :
		Resource(std::move(a_name), a_options), count(a_count), stride(a_desc.StructureByteStride)
	{
		CheckBufferDesc(a_desc, name, options.d3d11);
		if (!a_count || !a_desc.StructureByteStride)
			Refuse(name, fmt::format("a structured buffer needs elements and a stride ({} of {} bytes)", a_count, a_desc.StructureByteStride));
		const bool unordered = (a_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
		try {
			auto buffer = org::Buffer::CreateUnmaterializedStructuredBuffer(ContentLifetimeOf(options.lifetime), a_count, a_desc.StructureByteStride, unordered);
			PlaceBuffer(*buffer, name, Aliasable());
			graph = buffer;
			if (options.versioned && !Aliasable())
				bufferSlot = org::VersionedBuffer::Create(std::move(buffer));
		} catch (const std::exception& e) {
			Refuse(name, e.what());
		}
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
		graph = a_version->buffer;
		count = a_count;
		logger::info("[ORG] {}: adopted its version of {} elements", name, a_count);
	}
}
