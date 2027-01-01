// The D3D11 device and immediate context as native emulates them. Each operation runs as BasicRHI commands through the immediate
// context (RunOp), through a graph resource's ledger when it has one.

#include "RenderGraph/Native/NativeDeviceInternal.h"

#include <DirectXTex.h>
#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>

namespace RenderGraph::Engine::Native
{
	namespace
	{
		/** @brief rhi::FormatUsage bits, none for a format BasicRHI does not know. */
		std::uint32_t UsageOf(DXGI_FORMAT a_format)
		{
			const rhi::Format format = rhi::helpers::ToRHI(ResolveTypeless(a_format, 0));
			rhi::FormatSupport support{};
			if (format == rhi::Format::Unknown || g_device->Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok)
				return rhi::FU_None;
			return support.usage;
		}

		UINT FormatSupportOf(DXGI_FORMAT a_format)
		{
			const auto usage = UsageOf(a_format);
			UINT bits = 0;
			if (usage & rhi::FU_ShaderResource)
				bits |= D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_TEXTURE1D | D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_TEXTURE3D |
				        D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_MIP |
				        D3D11_FORMAT_SUPPORT_CPU_LOCKABLE | D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_CAST_WITHIN_BIT_LAYOUT;
			if (usage & rhi::FU_RenderTarget)
				bits |= D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_BLENDABLE | D3D11_FORMAT_SUPPORT_MIP_AUTOGEN | D3D11_FORMAT_SUPPORT_DISPLAY;
			if (usage & rhi::FU_DepthStencil)
				bits |= D3D11_FORMAT_SUPPORT_DEPTH_STENCIL | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON;
			if (usage & rhi::FU_UnorderedAccess)
				bits |= D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
			return bits;
		}

		/** @brief For the undeclared-access check's exemptions and the mover. Any thread. */
		void MarkWritten(NativeResource& a_record)
		{
			a_record.written.store(true, std::memory_order_relaxed);
			// graphOwned holds its final value once the record is tracked.
			if (a_record.ownership == NativeResource::Ownership::Tracked && a_record.graphOwned)
				::RenderGraph::Relocation::Unseal(*a_record.graphOwned);
		}

		/** @brief Whether a_key comes for the first time, for lines logged once. */
		bool FirstTime(const std::string& a_key)
		{
			static std::mutex s_mutex;
			static std::set<std::string> s_logged;
			std::scoped_lock lock(s_mutex);
			return s_logged.insert(a_key).second;
		}

		/** @brief An operation on an untracked resource, which nothing in the graph orders. Loading-screen uploads and some feature clears
		*  run this way, so it is only logged. */
		void NoteRaw(const char* a_operation, const NativeResource& a_record)
		{
			if (!RenderGraphRuntime::Get().IsActive())
				return;
			const auto key = fmt::format("{} on \"{}\"", a_operation, a_record.name);
			if (FirstTime(key))
				logger::info("[ORG native] {} runs outside the ledgers (no graph pass or graph resource orders it; logged once per operation and resource)", key);
		}

		void NoteRun(const char* a_operation, NativeResource& a_record, bool a_routed)
		{
			MarkWritten(a_record);
			if (!a_routed)
				NoteRaw(a_operation, a_record);
		}

		/** @brief The graph resource whose ledger an operation on a_record follows, or null. Commands must name its handle, since its barriers do. */
		std::shared_ptr<org::Resource> LedgerResourceOf(NativeResource& a_record)
		{
			if (a_record.kind != NativeResource::Kind::Image)
				return nullptr;
			// An exempt texture follows a ledger only once a write promoted it.
			if (a_record.ownership == NativeResource::Ownership::Exempt && !a_record.promoted.load(std::memory_order_acquire))
				return nullptr;
			// Not looked up by its image, which the mover may be changing.
			if (a_record.ownership == NativeResource::Ownership::Tracked && a_record.graphOwned)
				return a_record.graphOwned->IsRenderGraphManaged() ? a_record.graphOwned : nullptr;
			// A promoted exempt texture's, or a host image's import.
			const auto entry = ::RenderGraph::ImageRegistry::Find(reinterpret_cast<std::uint64_t>(a_record.image.image));
			return entry && entry->resource->IsRenderGraphManaged() ? entry->resource : nullptr;
		}

		/** @brief Promotes an exempt texture to tracked before its first context write. The build manager makes the change at its next poll. */
		void NoteWrite(NativeResource& a_record)
		{
			if (a_record.ownership != NativeResource::Ownership::Exempt || a_record.promoted.exchange(true, std::memory_order_acq_rel))
				return;
			std::shared_ptr<org::ExternalTextureResource> resource;
			if (const auto entry = ::RenderGraph::ImageRegistry::Find(reinterpret_cast<std::uint64_t>(a_record.image.image)))
				resource = std::dynamic_pointer_cast<org::ExternalTextureResource>(entry->resource);
			logger::info("[ORG native] {}: an exempt texture written after creation; promoted to tracked{}", a_record.name,
				resource ? ", graphs built again" : " (no graph read it yet)");
			if (!resource)
				return;
			::RenderGraph::Builds::Ask({ .change = [resource] { resource->SetGraphOwnership(org::Resource::GraphOwnership::GraphManaged); } },
				fmt::format("native texture '{}' written after creation", a_record.name));
		}

		void Unknown(const char* a_operation, const void* a_object)
		{
			if (FirstTime(a_operation))
				logger::warn("[ORG native] {} on \"{}\", which native did not make; nothing happens (logged once)", a_operation,
					a_object ? Tripwire::Describe(a_object).name : std::string("null"));
		}

		VkExtent3D MipExtent(const Shape& a_shape, uint32_t a_mip)
		{
			return { a_shape.Width(a_mip), a_shape.Height(a_mip), a_shape.Depth(a_mip) };
		}

		/** @brief One resource an operation uses, as its command needs it. */
		struct Use
		{
			NativeResource* record = nullptr;
			rhi::TextureSubresourceRange range{};
			rhi::ResourceLayout layout = rhi::ResourceLayout::Common;
			rhi::ResourceAccessType access = rhi::ResourceAccessType::Common;
			rhi::ResourceSyncState sync = rhi::ResourceSyncState::All;
		};

		/** @brief D3D12 transitions each plane of a depth-stencil image. */
		uint32_t PlanesOf(const NativeResource& a_record)
		{
			return (a_record.shape.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ? 2u : 1u;
		}

		rhi::TextureSubresourceRange AllOf(const NativeResource& a_record)
		{
			return { 0, a_record.shape.mips, 0, a_record.shape.layers, 0, PlanesOf(a_record) };
		}

		/** @brief a_sub is D3D11's index, mip + layer * mips. */
		rhi::TextureSubresourceRange SubresourceOf(const NativeResource& a_record, uint32_t a_sub)
		{
			return { a_sub % a_record.shape.mips, 1, a_sub / a_record.shape.mips, 1, 0, PlanesOf(a_record) };
		}

		/** @brief Moves each resource from Common into its use, or back. */
		void Transition(rhi::CommandList& a_list, std::span<const Use> a_uses, bool a_leave)
		{
			std::vector<rhi::TextureBarrier> textures;
			std::vector<rhi::BufferBarrier> buffers;
			for (const auto& use : a_uses) {
				if (!use.record || !use.record->resource)
					continue;
				const auto before = a_leave ? use : Use{ use.record, use.range };
				const auto after = a_leave ? Use{ use.record, use.range } : use;
				if (use.record->kind == NativeResource::Kind::Image) {
					auto& barrier = textures.emplace_back();
					barrier.texture = use.record->resource->GetHandle();
					barrier.range = use.range;
					barrier.beforeSync = before.sync;
					barrier.afterSync = after.sync;
					barrier.beforeAccess = before.access;
					barrier.afterAccess = after.access;
					barrier.beforeLayout = before.layout;
					barrier.afterLayout = after.layout;
				} else {
					auto& barrier = buffers.emplace_back();
					barrier.buffer = use.record->resource->GetHandle();
					barrier.beforeSync = before.sync;
					barrier.afterSync = after.sync;
					barrier.beforeAccess = before.access;
					barrier.afterAccess = after.access;
				}
			}
			if (!textures.empty() || !buffers.empty())
				a_list.Barriers({ { textures.data(), static_cast<uint32_t>(textures.size()) }, { buffers.data(), static_cast<uint32_t>(buffers.size()) }, {} });
		}

		Use CopySource(NativeResource& a_record, const rhi::TextureSubresourceRange& a_range)
		{
			return { &a_record, a_range, rhi::ResourceLayout::CopySource, rhi::ResourceAccessType::CopySource, rhi::ResourceSyncState::Copy };
		}

		Use CopyDest(NativeResource& a_record, const rhi::TextureSubresourceRange& a_range)
		{
			return { &a_record, a_range, rhi::ResourceLayout::CopyDest, rhi::ResourceAccessType::CopyDest, rhi::ResourceSyncState::Copy };
		}

		org::RangeSpec RangeOf(const NativeResource& a_record, const rhi::TextureSubresourceRange& a_range)
		{
			org::RangeSpec spec{};
			const auto& shape = a_record.shape;
			if (a_range.baseMip != 0 || a_range.mipCount != shape.mips) {
				spec.mipLower = { org::BoundType::From, a_range.baseMip };
				spec.mipUpper = { org::BoundType::UpTo, a_range.baseMip + a_range.mipCount - 1 };
			}
			if (a_range.baseLayer != 0 || a_range.layerCount != shape.layers) {
				spec.sliceLower = { org::BoundType::From, a_range.baseLayer };
				spec.sliceUpper = { org::BoundType::UpTo, a_range.baseLayer + a_range.layerCount - 1 };
			}
			return spec;
		}

		/** @brief The resources come in the uses' order. */
		using OpRecord = std::function<void(rhi::CommandList&, const Immediate::Descriptors&, std::span<const rhi::Resource>)>;

		/** @brief Runs one context operation. Uses with a graph resource go through its ledger, others move from Common and back. Returns 0
		*  only after the client's shutdown. */
		uint64_t RunOp(const std::string& a_label, std::span<const Use> a_uses, const OpRecord& a_record, std::vector<std::shared_ptr<const void>> a_keep,
			bool* a_routed = nullptr)
		{
			std::vector<rhi::Resource> handles;
			std::vector<std::shared_ptr<org::Resource>> ledgers;  // null for a use without one
			std::vector<Use> moved;
			std::vector<NativeResource*> used, untracked;
			std::vector<::RenderGraph::ExternalWork::Access> accesses, backToShaderRead;
			std::vector<std::shared_ptr<const void>> backKeep;
			handles.reserve(a_uses.size());
			ledgers.reserve(a_uses.size());
			const auto note = [](std::vector<NativeResource*>& a_into, NativeResource* a_record) {
				if (std::ranges::find(a_into, a_record) == a_into.end())
					a_into.push_back(a_record);
			};
			for (const auto& use : a_uses) {
				// A wrapped graph window has no import of its own: only its ledger has a handle.
				auto ledger = use.record ? LedgerResourceOf(*use.record) : nullptr;
				if (!use.record || (!ledger && !use.record->resource)) {
					// BasicRHI skips a command with an empty handle without a word.
					static std::atomic_flag s_noHandle;
					if (!s_noHandle.test_and_set())
						logger::error("[ORG native] {}: \"{}\" has neither a graph resource nor an import, so the operation does nothing (logged once)", a_label,
							use.record ? use.record->name : std::string("null"));
					handles.emplace_back();
					ledgers.emplace_back();
					continue;
				}
				note(used, use.record);
				if (ledger) {
					handles.emplace_back();
					ledgers.push_back(ledger);
					// A copy leaves a tracked image in the copy layout. A texture that only shaders read is also read through raw views, which no
					// graph pass moves back. D3D12's Common layout takes both copies and shader reads. No Vulkan layout does, so there a second
					// submission moves the texture back.
					const bool copy = use.layout == rhi::ResourceLayout::CopyDest || use.layout == rhi::ResourceLayout::CopySource;
					const rhi::ResourceLayout layout = copy && OnD3D12() ? rhi::ResourceLayout::Common : use.layout;
					accesses.push_back({ ledger.get(), RangeOf(*use.record, use.range), { use.access, layout, use.sync } });
					if (!OnD3D12() && use.record->OnlyShadersRead() && layout != rhi::ResourceLayout::ShaderResource &&
						std::ranges::none_of(backToShaderRead, [&](const auto& a_access) { return a_access.resource == ledger.get(); })) {
						backToShaderRead.push_back({ ledger.get(), RangeOf(*use.record, AllOf(*use.record)),
							{ rhi::ResourceAccessType::ShaderResource, rhi::ResourceLayout::ShaderResource, rhi::ResourceSyncState::All } });
						backKeep.push_back(ledger);
					}
					a_keep.push_back(std::move(ledger));
					continue;
				}
				handles.push_back(use.record->resource.Get());
				ledgers.emplace_back();
				moved.push_back(use);
				note(untracked, use.record);
			}
			if (a_routed)
				*a_routed = !accesses.empty();
			const auto body = [&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors) {
				// Read here, where the external client holds the resources in place: the mover may switch one until then.
				for (std::size_t i = 0; i < ledgers.size(); ++i)
					if (ledgers[i])
						handles[i] = ledgers[i]->GetAPIResource();
				Transition(a_list, moved, false);
				a_record(a_list, a_descriptors, handles);
				Transition(a_list, moved, true);
			};
			const uint64_t value =
				g_device->immediate.Run(a_label, { .accesses = accesses, .untracked = untracked, .used = used }, body, std::move(a_keep));
			if (!value || backToShaderRead.empty())
				return value;
			// No commands: the client's barriers move each image.
			static std::atomic_flag s_logged;
			if (!s_logged.test_and_set())
				logger::info(
					"[ORG native] {}: a context write left a shader-only texture outside shader-read; a second submission moves it back "
					"for raw views (logged once)",
					a_label);
			const Immediate::Work back{ .accesses = backToShaderRead, .used = used, .bindHeaps = false };
			return g_device->immediate.Run(a_label + " (back to shader-read)", back, [](rhi::CommandList&, const Immediate::Descriptors&) {}, std::move(backKeep));
		}

		/** @brief In whole blocks for block-compressed formats. */
		uint32_t FootprintExtent(const Shape& a_shape, uint32_t a_texels)
		{
			return a_shape.blocks ? (a_texels + 3u) & ~3u : a_texels;
		}

		/** @brief The texels an update writes in a subresource: a_box, or all of it. */
		VkExtent3D UpdateExtent(const Shape& a_shape, uint32_t a_sub, const D3D11_BOX* a_box)
		{
			return a_box ? VkExtent3D{ a_box->right - a_box->left, a_box->bottom - a_box->top, a_box->back - a_box->front } : MipExtent(a_shape, a_sub % a_shape.mips);
		}

		/** @brief Records the copy of a whole texture into another or into staging memory. The destination's first a_skippedMips mips are ones the
		*  source lacks. */
		void RecordCopyRhi(rhi::CommandList& a_list, const NativeResource& a_destination, rhi::ResourceHandle a_destinationHandle, uint32_t a_skippedMips,
			const NativeResource& a_source, rhi::ResourceHandle a_sourceHandle)
		{
			const Shape& source = a_source.shape;
			const Shape& destination = a_destination.shape;
			const uint32_t layers = (std::min)(source.layers, destination.layers);
			for (uint32_t layer = 0; layer < layers; ++layer) {
				for (uint32_t mip = 0; mip < source.mips && mip + a_skippedMips < destination.mips; ++mip) {
					const auto [width, height, depth] = MipExtent(source, mip);
					if (a_destination.kind == NativeResource::Kind::Staging) {
						const auto& entry = a_destination.layout[mip + a_skippedMips + layer * destination.mips];
						rhi::BufferTextureCopyFootprint copy{};
						copy.texture = a_sourceHandle;
						copy.buffer = a_destinationHandle;
						copy.mip = mip;
						copy.arraySlice = layer;
						copy.footprint = { entry.offset, entry.rowPitch, FootprintExtent(source, width), FootprintExtent(source, height), depth };
						a_list.CopyTextureToBuffer(copy);
						continue;
					}
					// The source has no extent, which names the whole subresource: D3D12 takes no box of a block-compressed mip smaller than a block.
					rhi::TextureCopyRegion from{};
					from.texture = a_sourceHandle;
					from.mip = mip;
					from.arraySlice = layer;
					rhi::TextureCopyRegion to{};
					to.texture = a_destinationHandle;
					to.mip = mip + a_skippedMips;
					to.arraySlice = layer;
					to.width = width;
					to.height = height;
					to.depth = depth;
					a_list.CopyTextureRegion(to, from);
				}
			}
		}

		/** @brief The use a clear outside a pass writes. The clear layouts, not the attachment ones: Vulkan clears the image as a transfer. */
		Use ClearUse(NativeResource& a_record, const rhi::TextureSubresourceRange& a_range, bool a_depth)
		{
			const rhi::TextureSubresourceRange range{ a_range.baseMip, a_range.mipCount, a_range.baseLayer, a_range.layerCount, 0, PlanesOf(a_record) };
			if (a_depth)
				return { &a_record, range, rhi::ResourceLayout::DepthStencilClear, rhi::ResourceAccessType::DepthStencilClear, rhi::ResourceSyncState::DepthStencil };
			return { &a_record, range, rhi::ResourceLayout::RenderTargetClear, rhi::ResourceAccessType::RenderTargetClear, rhi::ResourceSyncState::RenderTarget };
		}

		Use UnorderedUse(NativeResource& a_record, const rhi::TextureSubresourceRange& a_range)
		{
			return { &a_record, a_range, rhi::ResourceLayout::UnorderedAccess, rhi::ResourceAccessType::UnorderedAccessClear, rhi::ResourceSyncState::ClearUnorderedAccessView };
		}

		/** @brief Clears image subresources through an RTV or DSV, one view per mip. */
		void ClearImageRhi(rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, const NativeResource& a_record, rhi::ResourceHandle a_handle,
			const rhi::TextureSubresourceRange& a_range, const float a_color[4], bool a_depth, bool a_clearDepth, bool a_clearStencil, float a_depthValue,
			uint8_t a_stencil)
		{
			const auto& shape = a_record.shape;
			const bool layered = shape.layers > 1;
			const bool volume = shape.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D;
			for (uint32_t mip = a_range.baseMip; mip < a_range.baseMip + a_range.mipCount; ++mip) {
				const rhi::TextureSubresourceRange range{ mip, 1, a_range.baseLayer, a_range.layerCount, 0, PlanesOf(a_record) };
				if (a_depth) {
					rhi::DsvDesc desc{};
					desc.dimension = layered ? rhi::DsvDim::Texture2DArray : rhi::DsvDim::Texture2D;
					desc.range = range;
					desc.formatOverride = shape.viewFormat;
					// D3D12 and Vulkan both read the DSV when the clear is recorded, so its slot can be used again.
					if (g_device->Rhi().CreateDepthStencilView(a_descriptors.dsv, a_handle, desc) != rhi::Result::Ok)
						continue;
					a_list.ClearDepthStencilView(a_descriptors.dsv, a_clearDepth, a_clearStencil, a_depthValue, a_stencil);
				} else {
					rhi::RtvDesc desc{};
					desc.dimension = volume  ? rhi::RtvDim::Texture3D :
					                 layered ? rhi::RtvDim::Texture2DArray :
					                           rhi::RtvDim::Texture2D;
					desc.range = range;
					// D3D12's view of a volume takes the layers as depth slices, 0 for all of them.
					if (volume && OnD3D12())
						desc.range.layerCount = 0;
					if (g_device->Rhi().CreateRenderTargetView(a_descriptors.rtv, a_handle, desc) != rhi::Result::Ok)
						continue;
					rhi::ClearValue value{};
					value.type = rhi::ClearValueType::Color;
					value.format = shape.viewFormat;
					std::memcpy(value.rgba, a_color, sizeof(value.rgba));
					a_list.ClearRenderTargetView(a_descriptors.rtv, value);
				}
			}
		}

		/** @brief One mip of a texture. UavDesc{} zeroes only its union's first member, so every field is set. */
		rhi::UavDesc MipUav(const Shape& a_shape, uint32_t a_mip, uint32_t a_firstLayer, uint32_t a_layers)
		{
			rhi::UavDesc desc{};
			if (a_shape.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
				desc.dimension = rhi::UavDim::Texture3D;
				desc.texture3D.mipSlice = a_mip;
				desc.texture3D.firstWSlice = 0;
				desc.texture3D.wSize = a_shape.Depth(a_mip);
			} else if (a_shape.layers > 1) {
				desc.dimension = rhi::UavDim::Texture2DArray;
				desc.texture2DArray.mipSlice = a_mip;
				desc.texture2DArray.firstArraySlice = a_firstLayer;
				desc.texture2DArray.arraySize = a_layers;
				desc.texture2DArray.planeSlice = 0;
			} else {
				desc.dimension = rhi::UavDim::Texture2D;
				desc.texture2D.mipSlice = a_mip;
				desc.texture2D.planeSlice = 0;
			}
			return desc;
		}

		/** @brief Zeroes image subresources through UAVs, one per mip. */
		void ZeroUnorderedRhi(rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, const Shape& a_shape, const rhi::Resource& a_resource,
			const rhi::TextureSubresourceRange& a_range)
		{
			static_assert(Immediate::kUavsPerSlot >= D3D11_REQ_MIP_LEVELS, "a slot holds a UAV per mip of any D3D11 texture");
			const auto handle = a_resource.GetHandle();
			// D3D12 reads a UAV clear's descriptor when the list executes, so each clear needs its own pair.
			for (uint32_t i = 0; i < a_range.mipCount; ++i) {
				const uint32_t mip = a_range.baseMip + i;
				const rhi::DescriptorSlot shaderVisible{ a_descriptors.uavShaderVisible.heap, a_descriptors.uavShaderVisible.index + i };
				const rhi::DescriptorSlot cpu{ a_descriptors.uavCpu.heap, a_descriptors.uavCpu.index + i };
				const rhi::UavDesc desc = MipUav(a_shape, mip, a_range.baseLayer, a_range.layerCount);
				if (g_device->Rhi().CreateUnorderedAccessView(shaderVisible, handle, desc) != rhi::Result::Ok ||
					g_device->Rhi().CreateUnorderedAccessView(cpu, handle, desc) != rhi::Result::Ok)
					continue;
				a_list.ClearUavUint({ shaderVisible, cpu, a_resource }, rhi::UavClearUint{});
			}
		}

		rhi::TextureSubresourceRange ToRhiRange(const VkImageSubresourceRange& a_range)
		{
			const uint32_t planes = (a_range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) && (a_range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) ? 2u : 1u;
			return { a_range.baseMipLevel, a_range.levelCount, a_range.baseArrayLayer, a_range.layerCount, 0, planes };
		}

		/** @brief Staging and readback memory is mapped per call. */
		bool MappedForLife(const NativeResource& a_record)
		{
			return a_record.kind == NativeResource::Kind::Buffer && a_record.hostVisible && !a_record.readback;
		}

		/** @brief An upload buffer's memory, mapped on first use and never unmapped: the engine writes some constants after Unmap, but
		*  vkUnmapMemory may take the address away (Mesa's drivers do). Upload memory is coherent. */
		void* MapForLife(NativeResource& a_record)
		{
			if (void* const mapping = a_record.lifeMapping.load(std::memory_order_acquire))
				return mapping;
			void* data = nullptr;
			a_record.resource->Map(&data);
			if (!data)
				return nullptr;
			void* first = nullptr;
			if (a_record.lifeMapping.compare_exchange_strong(first, data, std::memory_order_acq_rel))
				return data;
			// Another thread mapped it first. Maps are counted, so this gives back only ours.
			a_record.resource->Unmap(0, 0);
			return first;
		}

		/** @brief Before the CPU touches a buffer the graph imported, waits for graph work up to the last sealed frame boundary. It must name
		*  only sealed work: later work may be queued behind this thread. */
		HRESULT WaitGraphReaders(const NativeResource& a_record, bool a_doNotWait)
		{
			if (a_record.kind != NativeResource::Kind::Buffer || !a_record.graphShared.load(std::memory_order_acquire))
				return S_OK;
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return S_OK;
			const auto sealed = org::host::SealedPoint(*host);
			if (sealed.Reached())
				return S_OK;
			if (a_doNotWait)
				return DXGI_ERROR_WAS_STILL_DRAWING;
			const auto start = std::chrono::steady_clock::now();
			org::runtime::NoteLateWait("the GPU (a buffer's graph readers)");
			if (!sealed.Wait())
				return DXGI_ERROR_DEVICE_REMOVED;
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::warn("[ORG native] CPU access to \"{}\" ({} bytes) waited {:.3f} ms for its graph readers (logged once)", a_record.name, a_record.size,
					std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
			return S_OK;
		}

		/** @brief A streamed texture's shell has no storage. */
		void RefuseShell(const char* a_operation, const NativeResource& a_shell)
		{
			if (FirstTime(a_operation))
				logger::error("[ORG native] {} \"{}\", a streamed texture: it has no storage of its own, so that is not done (logged once)", a_operation,
					a_shell.debugName.empty() ? a_shell.name : a_shell.debugName);
		}

		struct ShellWindow
		{
			std::shared_ptr<NativeResource> record;  // null when it has none, or none that is an image
			uint32_t missing = 0;                    // the shell's first levels, which the window does not hold
		};

		ShellWindow ReadWindow(NativeResource& a_shell, ID3D11Resource* a_texture)
		{
			auto record = WindowOf(a_shell);
			// Every shell is a 2D texture (CreateStreamShell).
			winrt::com_ptr<ID3D11Texture2D> texture;
			if (!record || record->kind != NativeResource::Kind::Image || FAILED(a_texture->QueryInterface(IID_PPV_ARGS(texture.put()))))
				return {};
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			const uint32_t shellMips = (std::max)(desc.MipLevels, 1u), held = record->shape.mips;
			return { std::move(record), shellMips > held ? shellMips - held : 0 };
		}

		/** @brief The view's mips and layers. A 3D texture has one layer, so a view of some of its slices gives the whole mip. */
		template <class ViewDesc>
		VkImageSubresourceRange ViewRange(const ViewDesc& a_desc, const Shape& a_shape, VkImageAspectFlags a_aspects)
		{
			VkImageSubresourceRange range{ a_aspects, 0, 1, 0, a_shape.layers };
			// DSV dimensions are RTV and UAV ones less one. After the shift all three number 1D 1, 1DARRAY 2, 2D 3, 2DARRAY 4, 2DMS 5,
			// 2DMSARRAY 6 and 3D 7, as far as each has them.
			int dimension = static_cast<int>(a_desc.ViewDimension);
			if constexpr (!std::is_same_v<ViewDesc, D3D11_DEPTH_STENCIL_VIEW_DESC>)
				--dimension;
			switch (dimension) {
			case 1:  // TEXTURE1D
				range.baseMipLevel = a_desc.Texture1D.MipSlice;
				range.layerCount = 1;
				break;
			case 2:  // TEXTURE1DARRAY
				range.baseMipLevel = a_desc.Texture1DArray.MipSlice;
				range.baseArrayLayer = a_desc.Texture1DArray.FirstArraySlice;
				range.layerCount = a_desc.Texture1DArray.ArraySize;
				break;
			case 3:  // TEXTURE2D
				range.baseMipLevel = a_desc.Texture2D.MipSlice;
				range.layerCount = 1;
				break;
			case 4:  // TEXTURE2DARRAY
				range.baseMipLevel = a_desc.Texture2DArray.MipSlice;
				range.baseArrayLayer = a_desc.Texture2DArray.FirstArraySlice;
				range.layerCount = a_desc.Texture2DArray.ArraySize;
				break;
			default:
				{
					bool known = false;
					// No multisampled UAVs, and no 3D depth views.
					if constexpr (!std::is_same_v<ViewDesc, D3D11_UNORDERED_ACCESS_VIEW_DESC>) {
						if (dimension == 5) {
							range.layerCount = 1;
							known = true;
						} else if (dimension == 6) {
							range.baseArrayLayer = a_desc.Texture2DMSArray.FirstArraySlice;
							range.layerCount = a_desc.Texture2DMSArray.ArraySize;
							known = true;
						}
					}
					if constexpr (!std::is_same_v<ViewDesc, D3D11_DEPTH_STENCIL_VIEW_DESC>) {
						// A volume's slices are no array layers, so a view of some covers them all.
						if (dimension == 7) {
							range.baseMipLevel = a_desc.Texture3D.MipSlice;
							known = true;
						}
					}
					if (!known)
						::RenderGraph::Fatal("native context", fmt::format("a view with dimension {}, whose subresources CS does not know", static_cast<int>(a_desc.ViewDimension)));
				}
			}
			range.layerCount = (std::min)(range.layerCount, a_shape.layers - (std::min)(range.baseArrayLayer, a_shape.layers));
			return range;
		}

		/** @brief Native has no D3D11 capture tool, so it records nothing. */
		class Annotation final : public ID3DUserDefinedAnnotation
		{
		public:
			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_riid == __uuidof(IUnknown) || a_riid == __uuidof(ID3DUserDefinedAnnotation)) {
					AddRef();
					*a_out = static_cast<ID3DUserDefinedAnnotation*>(this);
					return S_OK;
				}
				*a_out = nullptr;
				return E_NOINTERFACE;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG left = --refs;
				if (!left)
					delete this;
				return left;
			}
			INT STDMETHODCALLTYPE BeginEvent(LPCWSTR) override { return ++depth; }
			INT STDMETHODCALLTYPE EndEvent() override { return depth > 0 ? --depth : -1; }
			void STDMETHODCALLTYPE SetMarker(LPCWSTR) override {}
			BOOL STDMETHODCALLTYPE GetStatus() override { return FALSE; }

		private:
			std::atomic<ULONG> refs{ 1 };
			std::atomic<INT> depth{ 0 };
		};
	}

	namespace detail
	{
		HRESULT CheckFormatSupport(DXGI_FORMAT a_format, UINT* a_support)
		{
			if (!a_support)
				return E_POINTER;
			*a_support = FormatSupportOf(a_format);
			return *a_support ? S_OK : E_FAIL;
		}

		/** @brief Answers as a feature level 11.1 device would. */
		HRESULT CheckFeatureSupport(D3D11_FEATURE a_feature, void* a_data, UINT a_size)
		{
			if (!a_data)
				return E_INVALIDARG;
			const auto answer = [&](auto a_value) {
				if (a_size != sizeof(a_value))
					return E_INVALIDARG;
				std::memcpy(a_data, &a_value, sizeof(a_value));
				return S_OK;
			};
			switch (a_feature) {
			case D3D11_FEATURE_THREADING:
				return answer(D3D11_FEATURE_DATA_THREADING{ TRUE, FALSE });
			case D3D11_FEATURE_DOUBLES:
				return answer(D3D11_FEATURE_DATA_DOUBLES{ FALSE });
			case D3D11_FEATURE_FORMAT_SUPPORT:
				{
					if (a_size != sizeof(D3D11_FEATURE_DATA_FORMAT_SUPPORT))
						return E_INVALIDARG;
					auto* data = static_cast<D3D11_FEATURE_DATA_FORMAT_SUPPORT*>(a_data);
					data->OutFormatSupport = FormatSupportOf(data->InFormat);
					return S_OK;
				}
			case D3D11_FEATURE_FORMAT_SUPPORT2:
				{
					if (a_size != sizeof(D3D11_FEATURE_DATA_FORMAT_SUPPORT2))
						return E_INVALIDARG;
					auto* data = static_cast<D3D11_FEATURE_DATA_FORMAT_SUPPORT2*>(a_data);
					const auto usage = UsageOf(data->InFormat);
					data->OutFormatSupport2 = ((usage & rhi::FU_UnorderedAccess) ? D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE : 0) |
					                          ((usage & rhi::FU_UnorderedLoad) ? D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD : 0);
					return S_OK;
				}
			case D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS:
				return answer(D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS{ TRUE });
			case D3D11_FEATURE_D3D11_OPTIONS:
				return answer(D3D11_FEATURE_DATA_D3D11_OPTIONS{});
			case D3D11_FEATURE_ARCHITECTURE_INFO:
				return answer(D3D11_FEATURE_DATA_ARCHITECTURE_INFO{ FALSE });
			case D3D11_FEATURE_D3D9_OPTIONS:
				return answer(D3D11_FEATURE_DATA_D3D9_OPTIONS{ TRUE });
			case D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT:
				return answer(D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT{});
			default:
				{
					static std::atomic_flag logged;
					if (!logged.test_and_set())
						logger::warn("[ORG native] CheckFeatureSupport({}) has no native answer; refused", static_cast<int>(a_feature));
					return E_INVALIDARG;
				}
			}
		}

		std::shared_ptr<NativeResource> Resolve(const void* a_object)
		{
			if (auto owner = Tripwire::OwnerOf(a_object)) {
				auto& registry = GetRegistry();
				std::lock_guard guard(registry.lock);
				if (registry.live.contains(owner.get())) {
					return std::const_pointer_cast<NativeResource>(std::static_pointer_cast<const NativeResource>(owner));
				}
			}
			// A port's handle around a native one.
			IUnknown* const wrapped = Tripwire::WrappedOf(a_object);
			return wrapped && wrapped != a_object && Tripwire::IsHandle(wrapped) ? Resolve(wrapped) : nullptr;
		}

		std::shared_ptr<NativeResource> WindowOf(NativeResource& a_shell)
		{
			const auto window = a_shell.Window();
			return window ? Resolve(window.get()) : nullptr;
		}

		void RecordZero(rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, NativeResource& a_record, const rhi::Resource& a_texture,
			const ZeroWork& a_work, rhi::ResourceAccessType a_restAccess, rhi::ResourceSyncState a_restSync)
		{
			const auto range = AllOf(a_record);
			const Use use = a_work.way == ZeroWay::Depth     ? ClearUse(a_record, range, true) :
			                a_work.way == ZeroWay::Color     ? ClearUse(a_record, range, false) :
			                a_work.way == ZeroWay::Unordered ? UnorderedUse(a_record, range) :
			                                                   CopyDest(a_record, range);
			const rhi::ResourceHandle handle = a_texture.GetHandle();
			rhi::TextureBarrier barrier{};
			barrier.texture = handle;
			barrier.range = use.range;
			barrier.beforeSync = a_restSync;
			barrier.beforeAccess = a_restAccess;
			barrier.beforeLayout = rhi::ResourceLayout::Common;
			barrier.afterSync = use.sync;
			barrier.afterAccess = use.access;
			barrier.afterLayout = use.layout;
			a_list.Barriers({ { &barrier, 1 }, {}, {} });
			static constexpr float kZero[4]{};
			switch (a_work.way) {
			case ZeroWay::Depth:
				ClearImageRhi(a_list, a_descriptors, a_record, handle, range, nullptr, true, true, (a_record.shape.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0, 0.0f, 0);
				break;
			case ZeroWay::Color:
				ClearImageRhi(a_list, a_descriptors, a_record, handle, range, kZero, false, false, false, 0.0f, 0);
				break;
			case ZeroWay::Unordered:
				ZeroUnorderedRhi(a_list, a_descriptors, a_record.shape, a_texture, range);
				break;
			case ZeroWay::Copy:
				for (const auto& copy : a_work.copies)
					a_list.CopyBufferToTexture(copy);
				break;
			}
			std::swap(barrier.beforeSync, barrier.afterSync);
			std::swap(barrier.beforeAccess, barrier.afterAccess);
			std::swap(barrier.beforeLayout, barrier.afterLayout);
			a_list.Barriers({ { &barrier, 1 }, {}, {} });
		}

		void NoMemory(const char* a_operation, const NativeResource& a_record)
		{
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::error("[ORG native] {} on \"{}\" ({} bytes) got no CPU memory, so its contents are lost (logged once)", a_operation, a_record.name, a_record.size);
		}

		HRESULT ContextMap(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out)
		{
			if (!a_out)
				return E_INVALIDARG;
			*a_out = {};
			const auto record = Resolve(a_resource);
			if (!record) {
				Unknown("Map", a_resource);
				return E_INVALIDARG;
			}
			if (!record->hostVisible) {
				if (FirstTime("Map without CPU access"))
					logger::warn("[ORG native] Map on \"{}\", which has no CPU access (DEFAULT usage); refused as D3D11 does (logged once)", record->name);
				return E_INVALIDARG;
			}
			if (record->kind == NativeResource::Kind::Staging && a_subresource >= record->layout.size())
				return E_INVALIDARG;
			if (a_type != D3D11_MAP_READ)
				MarkWritten(*record);
			// A read waits for the GPU's writes and a write for its reads. DYNAMIC buffers are not renamed.
			if (a_type != D3D11_MAP_WRITE_NO_OVERWRITE) {
				const uint64_t use = record->lastUse.load(std::memory_order_acquire);
				if (!g_device->immediate.Done(use)) {
					if (a_flags & D3D11_MAP_FLAG_DO_NOT_WAIT)
						return DXGI_ERROR_WAS_STILL_DRAWING;
					if (!g_device->immediate.Wait(use))
						return DXGI_ERROR_DEVICE_REMOVED;
				}
				if (const HRESULT graph = WaitGraphReaders(*record, (a_flags & D3D11_MAP_FLAG_DO_NOT_WAIT) != 0); FAILED(graph))
					return graph;
			}
			void* data = nullptr;
			if (MappedForLife(*record))
				data = MapForLife(*record);
			else
				record->resource->Map(&data);
			if (!data) {
				NoMemory("Map", *record);
				return E_FAIL;
			}
			if (record->kind == NativeResource::Kind::Staging) {
				const auto& entry = record->layout[a_subresource];
				a_out->pData = static_cast<std::byte*>(data) + entry.offset;
				a_out->RowPitch = entry.rowPitch;
				a_out->DepthPitch = entry.depthPitch;
			} else {
				a_out->pData = data;
				a_out->RowPitch = a_out->DepthPitch = static_cast<UINT>(record->size);
			}
			return S_OK;
		}

		void ContextUnmap(ID3D11Resource* a_resource, UINT)
		{
			const auto record = Resolve(a_resource);
			if (!record || !record->hostVisible || MappedForLife(*record))
				return;
			record->resource->Unmap(0, record->readback ? 0 : record->size);
		}

		void ContextUpdateSubresource(ID3D11Resource* a_resource, UINT a_subresource, const D3D11_BOX* a_box, const void* a_data, UINT a_rowPitch, UINT a_depthPitch)
		{
			if (!a_data)
				return;
			const auto record = Resolve(a_resource);
			const auto map = [&](NativeResource* a_side) {
				void* data = nullptr;
				if (a_side)
					a_side->resource->Map(&data);
				if (!data)
					NoMemory("UpdateSubresource", *record);
				return static_cast<std::byte*>(data);
			};
			if (!record) {
				Unknown("UpdateSubresource", a_resource);
				return;
			}
			if (record->kind == NativeResource::Kind::Shell) {
				RefuseShell("UpdateSubresource into", *record);
				return;
			}
			if (record->kind == NativeResource::Kind::Buffer) {
				MarkWritten(*record);
				const uint64_t from = a_box ? a_box->left : 0;
				const uint64_t size = a_box ? a_box->right - a_box->left : record->size;
				if (!size || from + size > record->size)
					return;
				// Written directly when the GPU is done with the buffer, else through an upload buffer in the context's order.
				if (record->hostVisible && !record->readback && g_device->immediate.Done(record->lastUse.load(std::memory_order_acquire)) &&
					WaitGraphReaders(*record, false) == S_OK) {
					if (auto* const data = map(record.get())) {
						std::memcpy(data + from, a_data, size);
						record->resource->Unmap(from, size);
					}
					return;
				}
				NoteRaw("UpdateSubresource (buffer)", *record);
				auto upload = g_device->MakeUpload(size);
				auto* const data = map(upload.get());
				if (!data)
					return;
				std::memcpy(data, a_data, size);
				upload->resource->Unmap(0, size);
				const std::array uses{ CopySource(*upload, {}), CopyDest(*record, {}) };
				RunOp(
					"update buffer " + record->name, uses,
					[&](rhi::CommandList& a_list, const Immediate::Descriptors&, std::span<const rhi::Resource> a_handles) {
						a_list.CopyBufferRegion(a_handles[1].GetHandle(), from, a_handles[0].GetHandle(), 0, size);
					},
					{ upload, record });
				return;
			}

			const Shape& shape = record->shape;
			if (record->kind != NativeResource::Kind::Image || (shape.aspects & VK_IMAGE_ASPECT_STENCIL_BIT)) {
				if (FirstTime("UpdateSubresource: no such write"))
					logger::warn("[ORG native] UpdateSubresource into \"{}\", a staging or depth-stencil texture: native makes no such write (logged once)", record->name);
				return;
			}
			if (a_subresource >= shape.Subresources())
				return;
			const uint32_t mip = a_subresource % shape.mips;
			const VkExtent3D extent = UpdateExtent(shape, a_subresource, a_box);
			if (!extent.width || !extent.height || !extent.depth)
				return;
			const uint32_t rows = shape.Rows(extent.height);
			const uint32_t rowBytes = shape.RowBytes(extent.width);
			const uint32_t rowPitch = (rowBytes + 255u) & ~255u;
			NoteWrite(*record);
			auto upload = g_device->MakeUpload(uint64_t(rowPitch) * rows * extent.depth);
			auto* const data = map(upload.get());
			if (!data)
				return;
			for (uint32_t z = 0; z < extent.depth; ++z)
				for (uint32_t row = 0; row < rows; ++row)
					std::memcpy(data + (uint64_t(z) * rows + row) * rowPitch, static_cast<const std::byte*>(a_data) + size_t(z) * a_depthPitch + size_t(row) * a_rowPitch, rowBytes);
			upload->resource->Unmap(0, upload->size);
			bool routed = false;
			const std::array uses{ CopySource(*upload, {}), CopyDest(*record, SubresourceOf(*record, a_subresource)) };
			RunOp(
				"update texture " + record->name, uses,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors&, std::span<const rhi::Resource> a_handles) {
					rhi::BufferTextureCopyFootprint copy{};
					copy.texture = a_handles[1].GetHandle();
					copy.buffer = a_handles[0].GetHandle();
					copy.mip = mip;
					copy.arraySlice = a_subresource / shape.mips;
					if (a_box) {
						copy.x = a_box->left;
						copy.y = a_box->top;
						copy.z = a_box->front;
					}
					copy.footprint = { 0, rowPitch, FootprintExtent(shape, extent.width), FootprintExtent(shape, extent.height), extent.depth };
					a_list.CopyBufferToTexture(copy);
				},
				{ upload, record }, &routed);
			NoteRun("UpdateSubresource (texture)", *record, routed);
		}

		void ContextCopyResource(ID3D11Resource* a_destination, ID3D11Resource* a_source)
		{
			const auto destination = Resolve(a_destination);
			auto source = Resolve(a_source);
			if (!destination || !source) {
				Unknown("CopyResource", destination ? static_cast<const void*>(a_source) : a_destination);
				return;
			}
			if (destination->kind == NativeResource::Kind::Shell) {
				RefuseShell("CopyResource into", *destination);
				return;
			}
			uint32_t skippedMips = 0;
			if (source->kind == NativeResource::Kind::Shell) {
				auto window = ReadWindow(*source, a_source);
				if (!window.record || window.missing)
					RefuseShell("CopyResource of levels not loaded from", *source);
				if (!window.record)
					return;
				// What is loaded still goes to its place.
				skippedMips = window.missing;
				source = std::move(window.record);
			}
			// D3D11's runtime drops a copy onto itself.
			if (destination == source)
				return;
			NoteWrite(*destination);
			using Kind = NativeResource::Kind;
			const Shape& from = source->shape;
			const Shape& to = destination->shape;
			// The engine copies whole textures, and reads back only a save's picture. A write past a subresource would lose the device.
			const bool known = source->kind == Kind::Image &&
			                   (destination->kind == Kind::Image || (destination->kind == Kind::Staging && from.aspects == VK_IMAGE_ASPECT_COLOR_BIT));
			if (!known || from.width > to.Width(skippedMips) || from.height > to.Height(skippedMips) || from.depth > to.Depth(skippedMips)) {
				if (FirstTime("CopyResource: no such copy"))
					logger::warn("[ORG native] CopyResource from \"{}\" ({}x{}x{}) to \"{}\" ({}x{}x{}) is not a copy native makes (logged once)", source->name,
						from.width, from.height, from.depth, destination->name, to.width, to.height, to.depth);
				return;
			}
			const auto all = [](const NativeResource& a_record) { return a_record.kind == Kind::Image ? AllOf(a_record) : rhi::TextureSubresourceRange{}; };
			const std::array uses{ CopySource(*source, all(*source)), CopyDest(*destination, all(*destination)) };
			bool routed = false;
			RunOp(
				"copy " + source->name + " to " + destination->name, uses,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors&, std::span<const rhi::Resource> a_handles) {
					RecordCopyRhi(a_list, *destination, a_handles[1].GetHandle(), skippedMips, *source, a_handles[0].GetHandle());
				},
				{ destination, source }, &routed);
			NoteRun("CopyResource", *destination, routed);
		}

		void ContextClearRenderTargetView(ID3D11RenderTargetView* a_view, const FLOAT a_color[4])
		{
			const auto record = Resolve(a_view);
			if (!record || record->kind != NativeResource::Kind::Image || !a_color) {
				Unknown("ClearRenderTargetView", a_view);
				return;
			}
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			a_view->GetDesc(&desc);
			const auto range = ToRhiRange(ViewRange(desc, record->shape, VK_IMAGE_ASPECT_COLOR_BIT));
			const std::array uses{ ClearUse(*record, range, false) };
			std::array color{ a_color[0], a_color[1], a_color[2], a_color[3] };
			// The clear writes in the image's format, which for a typeless texture is not sRGB. A view that is then applies the curve here.
			if (DirectX::IsSRGB(desc.Format) && !rhi::helpers::IsSRGB(record->shape.viewFormat)) {
				DirectX::XMFLOAT4 encoded;
				DirectX::XMStoreFloat4(&encoded, DirectX::XMColorRGBToSRGB(DirectX::XMVectorSet(color[0], color[1], color[2], color[3])));
				color = { encoded.x, encoded.y, encoded.z, encoded.w };
			}
			bool routed = false;
			RunOp(
				"clear " + record->name, uses,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, std::span<const rhi::Resource> a_handles) {
					ClearImageRhi(a_list, a_descriptors, *record, a_handles[0].GetHandle(), range, color.data(), false, false, false, 0.0f, 0);
				},
				{ record }, &routed);
			NoteRun("ClearRenderTargetView", *record, routed);
		}

		void ContextClearDepthStencilView(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil)
		{
			const auto record = Resolve(a_view);
			if (!record || record->kind != NativeResource::Kind::Image) {
				Unknown("ClearDepthStencilView", a_view);
				return;
			}
			VkImageAspectFlags aspects = 0;
			if (a_flags & D3D11_CLEAR_DEPTH)
				aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
			if (a_flags & D3D11_CLEAR_STENCIL)
				aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
			aspects &= record->shape.aspects;
			if (!aspects)
				return;
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			a_view->GetDesc(&desc);
			const VkImageSubresourceRange range = ViewRange(desc, record->shape, aspects);
			const auto rhiRange = ToRhiRange(range);
			const bool depth = (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0, stencil = (aspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
			const std::array uses{ ClearUse(*record, rhiRange, true) };
			bool routed = false;
			RunOp(
				"clear depth " + record->name, uses,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, std::span<const rhi::Resource> a_handles) {
					ClearImageRhi(a_list, a_descriptors, *record, a_handles[0].GetHandle(), rhiRange, nullptr, true, depth, stencil, a_depth, a_stencil);
				},
				{ record }, &routed);
			NoteRun("ClearDepthStencilView", *record, routed);
		}

		/** @brief The engine's occlusion queries are detoured. Another plugin's queries measure nothing here. */
		void ContextEnd(ID3D11Asynchronous*) {}

		/** @brief Answers at once, so a reader that polls never waits: occlusion says hidden, timestamps are disjoint. */
		HRESULT ContextGetData(ID3D11Asynchronous* a_query, void* a_data, UINT a_size, UINT)
		{
			if (!a_query)
				return E_INVALIDARG;
			if (!a_data || !a_size)
				return S_OK;
			std::memset(a_data, 0, a_size);
			winrt::com_ptr<ID3D11Query> query;
			if (FAILED(a_query->QueryInterface(IID_PPV_ARGS(query.put()))) || !query)
				return S_OK;
			D3D11_QUERY_DESC desc{};
			query->GetDesc(&desc);
			if (desc.Query == D3D11_QUERY_TIMESTAMP_DISJOINT && a_size >= sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT)) {
				auto* disjoint = static_cast<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT*>(a_data);
				disjoint->Frequency = 1'000'000'000ull;
				disjoint->Disjoint = TRUE;
			} else if (desc.Query == D3D11_QUERY_EVENT && a_size >= sizeof(BOOL)) {
				*static_cast<BOOL*>(a_data) = TRUE;
			}
			return S_OK;
		}

		HRESULT ContextQueryInterface(REFIID a_riid, void** a_out)
		{
			if (!a_out)
				return E_POINTER;
			*a_out = nullptr;
			if (a_riid != __uuidof(ID3DUserDefinedAnnotation))
				return E_NOINTERFACE;
			static Annotation* s_annotation = new Annotation();  // kept for the process
			return s_annotation->QueryInterface(a_riid, a_out);
		}
	}
}
