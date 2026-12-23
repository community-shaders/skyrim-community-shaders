// The D3D11 device and immediate context as native mode emulates them: format and feature queries, Map and Unmap,
// UpdateSubresource, copies, GenerateMips, clears, queries and the annotation interface. Each operation runs as BasicRHI
// commands through the immediate context (RunOp), through a graph resource's ledger when it has one.

#include "RenderGraph/Native/NativeDeviceInternal.h"

#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>

namespace RenderGraph::Engine::Native
{
	namespace
	{
		/**
		 * @brief Converts one subresource between D3D11's interleaved depth-stencil texels and the GPU's separate planes.
		 * Depth is 4 bytes a texel, float or 24-bit UNORM. Stencil is 1 byte.
		 */
		void RepackDepthStencil(bool a_unpack, uint32_t a_texel, bool a_float, std::byte* a_main, uint32_t a_mainPitch, std::byte* a_depth, uint32_t a_depthPitch,
			std::byte* a_stencil, uint32_t a_stencilPitch, uint32_t a_width, uint32_t a_rows)
		{
			constexpr float kUnorm24 = 16777215.0f;
			for (uint32_t row = 0; row < a_rows; ++row) {
				std::byte* main = a_main + uint64_t(row) * a_mainPitch;
				std::byte* depth = a_depth + uint64_t(row) * a_depthPitch;
				std::byte* stencil = a_stencil + uint64_t(row) * a_stencilPitch;
				for (uint32_t x = 0; x < a_width; ++x) {
					std::byte* texel = main + uint64_t(x) * a_texel;
					uint32_t plane = 0;
					if (a_unpack) {
						std::memcpy(&plane, depth + uint64_t(x) * 4, 4);
						if (a_texel == 4) {
							uint32_t unorm = plane & 0xFFFFFFu;
							if (a_float) {
								float value = 0.0f;
								std::memcpy(&value, &plane, 4);
								unorm = static_cast<uint32_t>(std::clamp(value, 0.0f, 1.0f) * kUnorm24 + 0.5f);
							}
							const uint32_t packed = unorm | (uint32_t(std::to_integer<uint8_t>(stencil[x])) << 24);
							std::memcpy(texel, &packed, 4);
						} else {
							std::memcpy(texel, &plane, 4);
							texel[4] = stencil[x];
							std::memset(texel + 5, 0, 3);
						}
					} else {
						if (a_texel == 4) {
							uint32_t packed = 0;
							std::memcpy(&packed, texel, 4);
							plane = packed & 0xFFFFFFu;
							if (a_float) {
								const float value = static_cast<float>(plane) / kUnorm24;
								std::memcpy(&plane, &value, 4);
							}
							stencil[x] = static_cast<std::byte>(packed >> 24);
						} else {
							std::memcpy(&plane, texel, 4);
							stencil[x] = texel[4];
						}
						std::memcpy(depth + uint64_t(x) * 4, &plane, 4);
					}
				}
			}
		}

		// ---- The device's queries --------------------------------------------------------------------------------------------

		/** @brief D3D11_FORMAT_SUPPORT bits from what BasicRHI can do with a format. */
		UINT FormatSupportOf(DXGI_FORMAT a_format)
		{
			const rhi::Format format = rhi::helpers::ToRHI(ResolveTypeless(a_format, 0));
			rhi::FormatSupport support{};
			if (format == rhi::Format::Unknown || g_device->Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok)
				return 0;
			UINT bits = 0;
			if (support.usage & rhi::FU_ShaderResource)
				bits |= D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_TEXTURE1D | D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_TEXTURE3D |
				        D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_MIP |
				        D3D11_FORMAT_SUPPORT_CPU_LOCKABLE | D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_CAST_WITHIN_BIT_LAYOUT;
			if (support.usage & rhi::FU_RenderTarget)
				bits |= D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_BLENDABLE | D3D11_FORMAT_SUPPORT_MIP_AUTOGEN | D3D11_FORMAT_SUPPORT_DISPLAY;
			if (support.usage & rhi::FU_DepthStencil)
				bits |= D3D11_FORMAT_SUPPORT_DEPTH_STENCIL | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON;
			if (support.usage & rhi::FU_UnorderedAccess)
				bits |= D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
			return bits;
		}

		// ---- The immediate context -------------------------------------------------------------------------------------------

		/** @brief Marks a_record written since it was made, for the undeclared-access check's exemptions and the mover. Any thread. */
		void MarkWritten(NativeResource& a_record)
		{
			a_record.written.store(true, std::memory_order_relaxed);
			// graphOwned holds its final value once the record is tracked.
			if (a_record.ownership == NativeResource::Ownership::Tracked && a_record.graphOwned)
				::RenderGraph::Relocation::Unseal(*a_record.graphOwned);
		}

		/**
		 * @brief An operation on untracked resources outside every graph pass while the graph is active: no graph pass or graph
		 * resource orders it. Logged once per operation and resource. Loading-screen uploads and some feature clears still run this
		 * way, so it is not a tap error yet.
		 */
		void NoteRaw(const char* a_operation, const NativeResource& a_record)
		{
			if (!RenderGraphRuntime::Get().IsActive())
				return;
			static std::mutex s_mutex;
			static std::set<std::string> s_logged;
			auto key = fmt::format("{} on \"{}\"", a_operation, a_record.name);
			{
				std::scoped_lock lock(s_mutex);
				if (!s_logged.insert(key).second)
					return;
			}
			logger::info("[ORG native] {} runs outside the ledgers (no graph pass or graph resource orders it; logged once per operation and resource)", key);
		}

		/** @brief After a write RunOp ran: it marks its resource, and work nothing routed is outside the ledgers. */
		void NoteRun(const char* a_operation, NativeResource& a_record, bool a_routed)
		{
			MarkWritten(a_record);
			if (!a_routed)
				NoteRaw(a_operation, a_record);
		}

		/**
		 * @brief The graph resource whose ledger an operation on a_record follows, or null when none does.
		 * Commands must name this resource's own handle, since its barriers name that one.
		 */
		std::shared_ptr<org::Resource> LedgerResourceOf(NativeResource& a_record)
		{
			if (a_record.kind != NativeResource::Kind::Image)
				return nullptr;
			// An exempt texture follows a ledger only once a write promoted it.
			if (a_record.ownership == NativeResource::Ownership::Exempt && !a_record.promoted.load(std::memory_order_acquire))
				return nullptr;
			// A tracked texture's own. Not looked up by its image, which the mover may be changing.
			if (a_record.ownership == NativeResource::Ownership::Tracked && a_record.graphOwned)
				return a_record.graphOwned->IsRenderGraphManaged() ? a_record.graphOwned : nullptr;
			// The image's one graph resource: a promoted exempt texture's, or a host image's import.
			const auto entry = ::RenderGraph::ImageRegistry::Find(reinterpret_cast<std::uint64_t>(a_record.image.image));
			return entry && entry->resource->IsRenderGraphManaged() ? entry->resource : nullptr;
		}

		/**
		 * @brief Promotes an exempt texture to tracked before its first context write. The change goes through the build manager at the
		 * next poll, never synchronously. Logged once per texture.
		 */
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

		/** @brief Logs once per operation that its object was not made by the native device. */
		void Unknown(std::atomic_flag& a_logged, const char* a_operation, const void* a_object)
		{
			if (!a_logged.test_and_set())
				logger::warn("[ORG native] {} on \"{}\", which native mode did not make; nothing happens (logged once)", a_operation,
					a_object ? Tripwire::Describe(a_object).name : std::string("null"));
		}

		VkExtent3D MipExtent(const Shape& a_shape, uint32_t a_mip)
		{
			return { a_shape.Width(a_mip), a_shape.Height(a_mip), a_shape.Depth(a_mip) };
		}

		// ---- The context's work as BasicRHI commands -------------------------------------------------------------------------------

		/** @brief One resource an operation uses, with the layout, access and stages its command needs. */
		struct Use
		{
			NativeResource* record = nullptr;
			rhi::TextureSubresourceRange range{};
			rhi::ResourceLayout layout = rhi::ResourceLayout::Common;
			rhi::ResourceAccessType access = rhi::ResourceAccessType::Common;
			rhi::ResourceSyncState sync = rhi::ResourceSyncState::All;
		};

		/** @brief Two planes for a depth-stencil image, since D3D12 transitions each plane. */
		uint32_t PlanesOf(const NativeResource& a_record)
		{
			return (a_record.shape.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ? 2u : 1u;
		}

		rhi::TextureSubresourceRange AllOf(const NativeResource& a_record)
		{
			return { 0, a_record.shape.mips, 0, a_record.shape.layers, 0, PlanesOf(a_record) };
		}

		/** @brief One subresource by D3D11 index, mip + layer * mips. */
		rhi::TextureSubresourceRange SubresourceOf(const NativeResource& a_record, uint32_t a_sub)
		{
			return { a_sub % a_record.shape.mips, 1, a_sub / a_record.shape.mips, 1, 0, PlanesOf(a_record) };
		}

		/**
		 * @brief Moves each resource from Common into its use, or back. These barriers order the operation with the graph's epochs.
		 */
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

		/** @brief An image's range for ORG's external client. */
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

		/** @brief An operation's commands. The resources come in the uses' order. */
		using OpRecord = std::function<void(rhi::CommandList&, const Immediate::Descriptors&, std::span<const rhi::Resource>)>;

		/**
		 * @brief Runs one context operation with BasicRHI commands through the external client. Uses with a graph resource go through
		 * its ledger, others move from Common and back. Returns 0 only after the client's shutdown.
		 */
		uint64_t RunOp(const std::string& a_label, std::span<const Use> a_uses, const OpRecord& a_record, std::vector<std::shared_ptr<const void>> a_keep,
			bool* a_routed = nullptr)
		{
			std::vector<rhi::Resource> handles;
			std::vector<std::shared_ptr<org::Resource>> ledgers;  // by use, null for one with no ledger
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
				// A texture wrapped over a graph image (WrapTexture), such as kFRAMEBUFFER, has no import of its own: only its ledger
				// has a handle.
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
					// A copy leaves a tracked image in the layout its access names. Drawcall Limit Fix may read the image through a
					// raw view made while it rested in shader-read (an exempt texture a write promoted), which no graph pass moves
					// back. D3D12's Common layout takes copies and shader reads, so copies name it there and the raw view stays valid.
					// No Vulkan layout takes both, so on Vulkan a second submission moves a promoted exempt texture back to shader-read.
					const bool copy = use.layout == rhi::ResourceLayout::CopyDest || use.layout == rhi::ResourceLayout::CopySource;
					const rhi::ResourceLayout layout = copy && OnD3D12() ? rhi::ResourceLayout::Common : use.layout;
					accesses.push_back({ ledger.get(), RangeOf(*use.record, use.range), { use.access, layout, use.sync } });
					if (!OnD3D12() && use.record->ownership == NativeResource::Ownership::Exempt && layout != rhi::ResourceLayout::ShaderResource &&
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
			Immediate::Work work;
			work.accesses = accesses;
			work.untracked = untracked;
			work.used = used;
			const uint64_t value = g_device->immediate.Run(a_label, work, body, std::move(a_keep));
			if (!value || backToShaderRead.empty())
				return value;
			// No commands: the client's barriers move each image from where the operation left it.
			static std::atomic_flag s_logged;
			if (!s_logged.test_and_set())
				logger::info("[ORG native] {}: a context write left a promoted exempt texture outside shader-read; a second submission moves it back "
				             "for Drawcall Limit Fix's raw view (logged once)", a_label);
			Immediate::Work back;
			back.accesses = backToShaderRead;
			back.used = used;
			back.bindHeaps = false;
			return g_device->immediate.Run(a_label + " (back to shader-read)", back, [](rhi::CommandList&, const Immediate::Descriptors&) {}, std::move(backKeep));
		}

		/** @brief A footprint extent, in whole blocks for block-compressed formats. */
		uint32_t FootprintExtent(const Shape& a_shape, uint32_t a_texels)
		{
			return a_shape.blocks ? (a_texels + 3u) & ~3u : a_texels;
		}

		/** @brief Whether a region lies inside one mip of a_shape. Block-compressed extents count in whole blocks. */
		bool RegionInside(const Shape& a_shape, uint32_t a_mip, uint32_t a_x, uint32_t a_y, uint32_t a_z, uint32_t a_width, uint32_t a_height, uint32_t a_depth)
		{
			const uint32_t block = a_shape.BlockSize();
			const auto fits = [](uint64_t a_start, uint64_t a_size, uint64_t a_limit) { return a_start + a_size <= a_limit; };
			return fits(a_x, a_width, uint64_t(a_shape.Rows(a_shape.Width(a_mip))) * block) && fits(a_y, a_height, uint64_t(a_shape.Rows(a_shape.Height(a_mip))) * block) &&
			       fits(a_z, a_depth, a_shape.Depth(a_mip));
		}

		/** @brief The regions of one subresource copy between two images. A null a_box copies the whole source subresource. */
		std::pair<rhi::TextureCopyRegion, rhi::TextureCopyRegion> ImageCopyRegions(const NativeResource& a_destination, rhi::ResourceHandle a_destinationHandle,
			uint32_t a_destinationSub, uint32_t a_x, uint32_t a_y, uint32_t a_z, const NativeResource& a_source, rhi::ResourceHandle a_sourceHandle,
			uint32_t a_sourceSub, const D3D11_BOX* a_box)
		{
			const Shape& sourceShape = a_source.shape;
			const uint32_t sourceMip = a_sourceSub % sourceShape.mips;
			rhi::TextureCopyRegion from{};
			from.texture = a_sourceHandle;
			from.mip = sourceMip;
			from.arraySlice = a_sourceSub / sourceShape.mips;
			from.x = a_box ? a_box->left : 0;
			from.y = a_box ? a_box->top : 0;
			from.z = a_box ? a_box->front : 0;
			from.width = a_box ? a_box->right - a_box->left : sourceShape.Width(sourceMip);
			from.height = a_box ? a_box->bottom - a_box->top : sourceShape.Height(sourceMip);
			from.depth = a_box ? a_box->back - a_box->front : sourceShape.Depth(sourceMip);
			rhi::TextureCopyRegion to = from;
			to.texture = a_destinationHandle;
			to.mip = a_destinationSub % a_destination.shape.mips;
			to.arraySlice = a_destinationSub / a_destination.shape.mips;
			to.x = a_x;
			to.y = a_y;
			to.z = a_z;
			return { to, from };
		}

		/** @brief Whether the depth plane holds floats in a buffer copy. True for D32S8X24, and for D24 where BasicRHI stores it as D32S8. */
		bool DepthPlaneFloat(const NativeResource& a_image)
		{
			if (a_image.shape.blockBytes == 8)
				return true;
			return !OnD3D12() && a_image.image.format == VK_FORMAT_D32_SFLOAT_S8_UINT;
		}

		void BounceBarrier(rhi::CommandList& a_list, const NativeResource& a_bounce, rhi::ResourceAccessType a_before, rhi::ResourceAccessType a_after)
		{
			rhi::BufferBarrier barrier{};
			barrier.buffer = a_bounce.resource->GetHandle();
			barrier.beforeSync = a_before == rhi::ResourceAccessType::Common ? rhi::ResourceSyncState::All : rhi::ResourceSyncState::Copy;
			barrier.afterSync = rhi::ResourceSyncState::Copy;
			barrier.beforeAccess = a_before;
			barrier.afterAccess = a_after;
			a_list.Barriers({ {}, { &barrier, 1 }, {} });
		}

		struct StagingRows
		{
			uint32_t rows = 0, rowBytes = 0, depth = 1;
			uint64_t start = 0;
			uint32_t rowPitch = 0, depthPitch = 0;
			uint64_t At(uint32_t a_z, uint32_t a_row) const { return start + uint64_t(a_z) * depthPitch + uint64_t(a_row) * rowPitch; }
		};

		StagingRows RowsOf(const NativeResource& a_staging, uint32_t a_sub, uint32_t a_x, uint32_t a_y, uint32_t a_z, uint32_t a_width, uint32_t a_height, uint32_t a_depth)
		{
			const auto& shape = a_staging.shape;
			const auto& entry = a_staging.layout[a_sub];
			const uint32_t block = shape.BlockSize();
			StagingRows rows;
			rows.rows = shape.Rows(a_height);
			rows.rowBytes = shape.RowBytes(a_width);
			rows.depth = a_depth;
			rows.rowPitch = entry.rowPitch;
			rows.depthPitch = entry.depthPitch;
			rows.start = entry.offset + uint64_t(a_z) * entry.depthPitch + uint64_t(a_y / block) * entry.rowPitch + uint64_t(a_x / block) * shape.blockBytes;
			return rows;
		}

		/**
		 * @brief Whether a footprint of a_height rows steps from slice to slice as a_staging does. A footprint has no slice pitch: its
		 * slices follow each other at its own height, which is short of the staging's when a box takes a part of it.
		 */
		bool SlicesLineUp(const NativeResource& a_staging, uint32_t a_sub, uint32_t a_height, uint32_t a_depth)
		{
			const auto& shape = a_staging.shape;
			return a_depth <= 1 || shape.Rows(a_height) == shape.Rows(shape.Height(a_sub % shape.mips));
		}

		/** @brief The bounce buffer's row pitch, with rows aligned to 256 bytes as every backend's footprints require. */
		uint32_t BouncePitch(const StagingRows& a_rows)
		{
			return (a_rows.rowBytes + 255u) & ~255u;
		}

		/**
		 * @brief Records one subresource region copy between any two of buffer, image and staging texture. Footprints need aligned
		 * offsets, so a staging region inside a subresource goes through a_bounce. False when the pair cannot be copied.
		 */
		bool RecordCopyRhi(rhi::CommandList& a_list, const NativeResource& a_destination, rhi::ResourceHandle a_destinationHandle, uint32_t a_destinationSub,
			uint32_t a_x, uint32_t a_y, uint32_t a_z, const NativeResource& a_source, rhi::ResourceHandle a_sourceHandle, uint32_t a_sourceSub, const D3D11_BOX* a_box,
			const NativeResource* a_bounce)
		{
			using Kind = NativeResource::Kind;
			const bool sourceBuffer = a_source.kind == Kind::Buffer;
			const bool destinationBuffer = a_destination.kind == Kind::Buffer;
			if (sourceBuffer || destinationBuffer) {
				if (!sourceBuffer || !destinationBuffer)
					return false;
				const uint64_t from = a_box ? a_box->left : 0;
				const uint64_t size = a_box ? a_box->right - a_box->left : (std::min)(a_source.size, a_destination.size);
				if (from + size > a_source.size || a_x + size > a_destination.size)
					return false;
				a_list.CopyBufferRegion(a_destinationHandle, a_x, a_sourceHandle, from, size);
				return true;
			}
			const Shape& sourceShape = a_source.shape;
			const Shape& destinationShape = a_destination.shape;
			if (a_sourceSub >= sourceShape.Subresources() || a_destinationSub >= destinationShape.Subresources())
				return false;
			const uint32_t sourceMip = a_sourceSub % sourceShape.mips;
			const uint32_t sourceLayer = a_sourceSub / sourceShape.mips;
			const uint32_t destinationMip = a_destinationSub % destinationShape.mips;
			const uint32_t destinationLayer = a_destinationSub / destinationShape.mips;
			const uint32_t width = a_box ? a_box->right - a_box->left : sourceShape.Width(sourceMip);
			const uint32_t height = a_box ? a_box->bottom - a_box->top : sourceShape.Height(sourceMip);
			const uint32_t depth = a_box ? a_box->back - a_box->front : sourceShape.Depth(sourceMip);
			if (a_source.kind == Kind::Image && a_destination.kind == Kind::Image) {
				const auto [to, from] = ImageCopyRegions(a_destination, a_destinationHandle, a_destinationSub, a_x, a_y, a_z, a_source, a_sourceHandle, a_sourceSub, a_box);
				// A region past either subresource would read or write past its image, and a write there loses the device. D3D11's
				// runtime drops such a copy. Formats of different block sizes copy in blocks, which this check does not cover.
				if (sourceShape.blocks == destinationShape.blocks &&
					(!RegionInside(sourceShape, from.mip, from.x, from.y, from.z, from.width, from.height, from.depth) ||
						!RegionInside(destinationShape, to.mip, to.x, to.y, to.z, to.width, to.height, to.depth))) {
					static std::atomic<uint32_t> logged{ 0 };
					if (logged.fetch_add(1, std::memory_order_relaxed) < 32)
						logger::error(
							"[ORG native] a copy from \"{}\" ({}x{}x{}, mip {}) to \"{}\" ({}x{}x{}, mip {}) of {}x{}x{} at ({}, {}, {}) is outside a "
							"subresource; dropped as D3D11 drops it",
							a_source.name, sourceShape.Width(from.mip), sourceShape.Height(from.mip), sourceShape.Depth(from.mip), from.mip, a_destination.name,
							destinationShape.Width(to.mip), destinationShape.Height(to.mip), destinationShape.Depth(to.mip), to.mip, from.width, from.height,
							from.depth, to.x, to.y, to.z);
					return false;
				}
				a_list.CopyTextureRegion(to, from);
				return true;
			}
			if (a_source.kind == Kind::Image && a_destination.kind == Kind::Staging) {
				rhi::BufferTextureCopyFootprint copy{};
				copy.texture = a_sourceHandle;
				copy.buffer = a_destinationHandle;
				copy.mip = sourceMip;
				copy.arraySlice = sourceLayer;
				const auto& entry = a_destination.layout[a_destinationSub];
				if (sourceShape.aspects != VK_IMAGE_ASPECT_COLOR_BIT) {
					// D3D11 copies a depth subresource whole. With stencil each plane goes to its own area.
					if (a_box || a_x || a_y || a_z)
						return false;
					copy.footprint = { entry.offset, entry.rowPitch, sourceShape.Width(sourceMip), sourceShape.Height(sourceMip), 1 };
					if (!StencilTexelBytes(sourceShape)) {
						a_list.CopyTextureToBuffer(copy);
						return true;
					}
					if (!StencilTexelBytes(destinationShape))
						return false;
					copy.footprint.offset = entry.depthOffset;
					copy.footprint.rowPitch = entry.depthRowPitch;
					copy.plane = 0;
					a_list.CopyTextureToBuffer(copy);
					copy.footprint.offset = entry.stencilOffset;
					copy.footprint.rowPitch = entry.stencilRowPitch;
					copy.plane = 1;
					a_list.CopyTextureToBuffer(copy);
					return true;
				}
				copy.x = a_box ? a_box->left : 0;
				copy.y = a_box ? a_box->top : 0;
				copy.z = a_box ? a_box->front : 0;
				copy.footprint = { entry.offset, entry.rowPitch, FootprintExtent(sourceShape, width), FootprintExtent(sourceShape, height), depth };
				if (!a_x && !a_y && !a_z && SlicesLineUp(a_destination, a_destinationSub, height, depth)) {
					a_list.CopyTextureToBuffer(copy);
					return true;
				}
				if (!a_bounce)
					return false;
				const auto rows = RowsOf(a_destination, a_destinationSub, a_x, a_y, a_z, width, height, depth);
				const uint32_t pitch = BouncePitch(rows);
				copy.buffer = a_bounce->resource->GetHandle();
				copy.footprint.offset = 0;
				copy.footprint.rowPitch = pitch;
				BounceBarrier(a_list, *a_bounce, rhi::ResourceAccessType::Common, rhi::ResourceAccessType::CopyDest);
				a_list.CopyTextureToBuffer(copy);
				BounceBarrier(a_list, *a_bounce, rhi::ResourceAccessType::CopyDest, rhi::ResourceAccessType::CopySource);
				for (uint32_t z = 0; z < rows.depth; ++z)
					for (uint32_t row = 0; row < rows.rows; ++row)
						a_list.CopyBufferRegion(a_destinationHandle, rows.At(z, row), copy.buffer, (uint64_t(z) * rows.rows + row) * pitch, rows.rowBytes);
				return true;
			}
			if (a_source.kind == Kind::Staging && a_destination.kind == Kind::Image) {
				rhi::BufferTextureCopyFootprint copy{};
				copy.texture = a_destinationHandle;
				copy.buffer = a_sourceHandle;
				copy.mip = destinationMip;
				copy.arraySlice = destinationLayer;
				copy.x = a_x;
				copy.y = a_y;
				copy.z = a_z;
				const auto& entry = a_source.layout[a_sourceSub];
				if (destinationShape.aspects != VK_IMAGE_ASPECT_COLOR_BIT) {
					if (a_box || a_x || a_y || a_z)
						return false;
					copy.footprint = { entry.offset, entry.rowPitch, destinationShape.Width(destinationMip), destinationShape.Height(destinationMip), 1 };
					if (!StencilTexelBytes(destinationShape)) {
						a_list.CopyBufferToTexture(copy);
						return true;
					}
					if (!StencilTexelBytes(sourceShape))
						return false;
					copy.footprint.offset = entry.depthOffset;
					copy.footprint.rowPitch = entry.depthRowPitch;
					copy.plane = 0;
					a_list.CopyBufferToTexture(copy);
					copy.footprint.offset = entry.stencilOffset;
					copy.footprint.rowPitch = entry.stencilRowPitch;
					copy.plane = 1;
					a_list.CopyBufferToTexture(copy);
					return true;
				}
				copy.footprint = { entry.offset, entry.rowPitch, FootprintExtent(sourceShape, width), FootprintExtent(sourceShape, height), depth };
				if ((!a_box || (!a_box->left && !a_box->top && !a_box->front)) && SlicesLineUp(a_source, a_sourceSub, height, depth)) {
					a_list.CopyBufferToTexture(copy);
					return true;
				}
				if (!a_bounce)
					return false;
				const auto rows = RowsOf(a_source, a_sourceSub, a_box ? a_box->left : 0, a_box ? a_box->top : 0, a_box ? a_box->front : 0, width, height, depth);
				const uint32_t pitch = BouncePitch(rows);
				const auto bounce = a_bounce->resource->GetHandle();
				BounceBarrier(a_list, *a_bounce, rhi::ResourceAccessType::Common, rhi::ResourceAccessType::CopyDest);
				for (uint32_t z = 0; z < rows.depth; ++z)
					for (uint32_t row = 0; row < rows.rows; ++row)
						a_list.CopyBufferRegion(bounce, (uint64_t(z) * rows.rows + row) * pitch, a_sourceHandle, rows.At(z, row), rows.rowBytes);
				BounceBarrier(a_list, *a_bounce, rhi::ResourceAccessType::CopyDest, rhi::ResourceAccessType::CopySource);
				copy.buffer = bounce;
				copy.footprint.offset = 0;
				copy.footprint.rowPitch = pitch;
				a_list.CopyBufferToTexture(copy);
				return true;
			}
			// Texel sizes must match for a staging to staging copy.
			if (sourceShape.blockBytes != destinationShape.blockBytes || sourceShape.BlockSize() != destinationShape.BlockSize())
				return false;
			const auto& sourceEntry = a_source.layout[a_sourceSub];
			const auto& destinationEntry = a_destination.layout[a_destinationSub];
			if (!a_box && !a_x && !a_y && !a_z && sourceEntry.rowPitch == destinationEntry.rowPitch && sourceEntry.depthPitch == destinationEntry.depthPitch) {
				a_list.CopyBufferRegion(a_destinationHandle, destinationEntry.offset, a_sourceHandle, sourceEntry.offset,
					uint64_t(sourceEntry.depthPitch) * sourceShape.Depth(sourceMip));
				return true;
			}
			const auto from = RowsOf(a_source, a_sourceSub, a_box ? a_box->left : 0, a_box ? a_box->top : 0, a_box ? a_box->front : 0, width, height, depth);
			const auto to = RowsOf(a_destination, a_destinationSub, a_x, a_y, a_z, width, height, depth);
			for (uint32_t z = 0; z < from.depth; ++z)
				for (uint32_t row = 0; row < from.rows; ++row)
					a_list.CopyBufferRegion(a_destinationHandle, to.At(z, row), a_sourceHandle, from.At(z, row), from.rowBytes);
			return true;
		}

		/** @brief Converts depth-stencil staging between CPU texels and plane areas. The caller must have waited for the GPU. */
		void RepackStaging(NativeResource& a_staging, bool a_unpack, bool a_float, uint32_t a_sub = UINT32_MAX)
		{
			const uint32_t texel = StencilTexelBytes(a_staging.shape);
			if (!texel)
				return;
			void* data = nullptr;
			a_staging.resource->Map(&data);
			if (!data)
				return;
			auto* base = static_cast<std::byte*>(data);
			for (uint32_t sub = 0; sub < a_staging.layout.size(); ++sub) {
				if (a_sub != UINT32_MAX && sub != a_sub)
					continue;
				const auto& entry = a_staging.layout[sub];
				const uint32_t mip = sub % a_staging.shape.mips;
				RepackDepthStencil(a_unpack, texel, a_float, base + entry.offset, entry.rowPitch, base + entry.depthOffset, entry.depthRowPitch, base + entry.stencilOffset,
					entry.stencilRowPitch, a_staging.shape.Width(mip), a_staging.shape.Height(mip));
			}
			a_staging.resource->Unmap(0, a_unpack ? 0 : a_staging.size);
		}

		/** @brief Rebuilds the CPU texels from the planes if a copy wrote them since. */
		void UnpackStagingIfNewer(NativeResource& a_staging)
		{
			if (a_staging.planesNewer.exchange(false, std::memory_order_acq_rel))
				RepackStaging(a_staging, true, a_staging.planeFloat);
		}

		/**
		 * @brief A copy through RunOp, of one subresource or with a_all every shared one. a_recorded is false when native mode cannot
		 * make that copy. Returns 0 when nothing was submitted.
		 */
		uint64_t CopyRhi(const std::string& a_label, const std::shared_ptr<NativeResource>& a_destination, const std::shared_ptr<NativeResource>& a_source, bool a_all,
			uint32_t a_destinationSub, uint32_t a_x, uint32_t a_y, uint32_t a_z, uint32_t a_sourceSub, const D3D11_BOX* a_box, bool& a_recorded, bool* a_routed)
		{
			using Kind = NativeResource::Kind;
			a_recorded = true;
			const bool buffers = a_destination->kind == Kind::Buffer || a_source->kind == Kind::Buffer;
			const uint32_t count = buffers || !a_all ? 1u : (std::min)(a_destination->shape.Subresources(), a_source->shape.Subresources());
			const auto rangeOf = [&](NativeResource& a_record, uint32_t a_sub) {
				if (a_record.kind != Kind::Image)
					return rhi::TextureSubresourceRange{};
				return a_all ? AllOf(a_record) : SubresourceOf(a_record, a_sub);
			};
			if (!buffers && !a_all && (a_sourceSub >= a_source->shape.Subresources() || a_destinationSub >= a_destination->shape.Subresources())) {
				a_recorded = false;
				return 0;
			}
			std::vector<std::shared_ptr<const void>> keep{ a_destination, a_source };
			std::shared_ptr<NativeResource> bounce;
			if (!buffers && !a_all) {
				const uint32_t mip = a_sourceSub % a_source->shape.mips;
				const uint32_t width = a_box ? a_box->right - a_box->left : a_source->shape.Width(mip);
				const uint32_t height = a_box ? a_box->bottom - a_box->top : a_source->shape.Height(mip);
				const uint32_t depth = a_box ? a_box->back - a_box->front : a_source->shape.Depth(mip);
				const bool intoStaging = a_source->kind == Kind::Image && a_destination->kind == Kind::Staging &&
				                         (a_x || a_y || a_z || !SlicesLineUp(*a_destination, a_destinationSub, height, depth));
				const bool fromStaging = a_source->kind == Kind::Staging && a_destination->kind == Kind::Image &&
				                         ((a_box && (a_box->left || a_box->top || a_box->front)) || !SlicesLineUp(*a_source, a_sourceSub, height, depth));
				if (intoStaging || fromStaging) {
					const auto& staging = intoStaging ? *a_destination : *a_source;
					const uint32_t sub = intoStaging ? a_destinationSub : a_sourceSub;
					const auto rows = RowsOf(staging, sub, 0, 0, 0, width, height, depth);
					bounce = g_device->MakeBounce(uint64_t(BouncePitch(rows)) * rows.rows * rows.depth);
					if (!bounce) {
						a_recorded = false;
						return 0;
					}
					keep.push_back(bounce);
				}
			}
			// Depth-stencil staging must have its planes made from the CPU texels before a copy reads them.
			const bool stencilSource = a_source->kind == Kind::Staging && StencilTexelBytes(a_source->shape);
			const bool stencilDestination = a_destination->kind == Kind::Staging && StencilTexelBytes(a_destination->shape);
			if (stencilSource) {
				if (!g_device->immediate.Wait(a_source->lastUse.load(std::memory_order_acquire))) {
					a_recorded = false;
					return 0;
				}
				UnpackStagingIfNewer(*a_source);
				if (a_destination->kind == Kind::Image)
					RepackStaging(*a_source, false, DepthPlaneFloat(*a_destination), a_all ? UINT32_MAX : a_sourceSub);
			}
			if (stencilDestination && a_source->kind == Kind::Staging) {
				// Make the destination's CPU texels from its planes first, so a partial region keeps the rest.
				if (!g_device->immediate.Wait(a_destination->lastUse.load(std::memory_order_acquire))) {
					a_recorded = false;
					return 0;
				}
				UnpackStagingIfNewer(*a_destination);
			}
			const std::array uses{ CopySource(*a_source, rangeOf(*a_source, a_sourceSub)), CopyDest(*a_destination, rangeOf(*a_destination, a_destinationSub)) };
			const uint64_t value = RunOp(
				a_label, uses,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors&, std::span<const rhi::Resource> a_handles) {
					const auto from = a_handles[0].GetHandle();
					const auto to = a_handles[1].GetHandle();
					if (!a_all || buffers) {
						a_recorded = RecordCopyRhi(a_list, *a_destination, to, a_destinationSub, a_x, a_y, a_z, *a_source, from, a_sourceSub, a_box, bounce.get());
						return;
					}
					for (uint32_t sub = 0; sub < count; ++sub)
						a_recorded = RecordCopyRhi(a_list, *a_destination, to, sub, 0, 0, 0, *a_source, from, sub, nullptr, nullptr) && a_recorded;
				},
				std::move(keep), a_routed);
			if (value && a_recorded && stencilDestination && a_source->kind == Kind::Image) {
				a_destination->planeFloat = DepthPlaneFloat(*a_source);
				a_destination->planesNewer.store(true, std::memory_order_release);
			}
			return value;
		}

		/**
		 * @brief The use a clear outside a pass writes, as render target or as depth on both planes. The clear layouts, not the attachment ones:
		 * Vulkan clears the image as a transfer. D3D12 maps both to the same state.
		 */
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

		/** @brief Clears image subresources through an RTV or DSV. The image must already be in its clear state. */
		void ClearImageRhi(rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, const NativeResource& a_record, rhi::ResourceHandle a_handle,
			const rhi::TextureSubresourceRange& a_range, const float a_color[4], bool a_depth, bool a_clearDepth, bool a_clearStencil, float a_depthValue,
			uint8_t a_stencil)
		{
			const auto& shape = a_record.shape;
			const bool layered = shape.layers > 1;
			// One mip at a time, since a view names one mip.
			for (uint32_t mip = a_range.baseMip; mip < a_range.baseMip + a_range.mipCount; ++mip) {
				const rhi::TextureSubresourceRange range{ mip, 1, a_range.baseLayer, a_range.layerCount, 0, PlanesOf(a_record) };
				if (a_depth) {
					rhi::DsvDesc desc{};
					desc.dimension = layered ? rhi::DsvDim::Texture2DArray : rhi::DsvDim::Texture2D;
					desc.range = range;
					desc.formatOverride = shape.viewFormat;
					// Reusing the slot's DSV is safe because D3D12 and Vulkan both read it when the clear is recorded.
					if (g_device->Rhi().CreateDepthStencilView(a_descriptors.dsv, a_handle, desc) != rhi::Result::Ok)
						continue;
					a_list.ClearDepthStencilView(a_descriptors.dsv, a_clearDepth, a_clearStencil, a_depthValue, a_stencil);
				} else {
					rhi::RtvDesc desc{};
					desc.dimension = shape.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? rhi::RtvDim::Texture3D :
					                 layered                                               ? rhi::RtvDim::Texture2DArray :
					                                                                         rhi::RtvDim::Texture2D;
					desc.range = range;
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

		/** @brief Clears image subresources or a buffer range through a UAV, one view per mip. The resource must be in UAV state. */
		void ClearUnorderedRhi(rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, const NativeResource& a_record, const rhi::Resource& a_resource,
			const rhi::TextureSubresourceRange& a_range, uint64_t a_offset, uint64_t a_size, const uint32_t a_uints[4], const float a_floats[4])
		{
			static_assert(Immediate::kUavsPerSlot >= D3D11_REQ_MIP_LEVELS, "a slot holds a UAV per mip of any D3D11 texture");
			const bool image = a_record.kind == NativeResource::Kind::Image;
			const auto handle = a_resource.GetHandle();
			// Each clear needs its own descriptor pair, since D3D12 reads a UAV clear's descriptor when the list executes.
			uint32_t next = 0;
			const auto clear = [&](const rhi::UavDesc& a_desc) {
				if (next >= Immediate::kUavsPerSlot)
					return;
				const rhi::DescriptorSlot shaderVisible{ a_descriptors.uavShaderVisible.heap, a_descriptors.uavShaderVisible.index + next };
				const rhi::DescriptorSlot cpu{ a_descriptors.uavCpu.heap, a_descriptors.uavCpu.index + next };
				++next;
				if (g_device->Rhi().CreateUnorderedAccessView(shaderVisible, handle, a_desc) != rhi::Result::Ok ||
					g_device->Rhi().CreateUnorderedAccessView(cpu, handle, a_desc) != rhi::Result::Ok)
					return;
				const rhi::UavClearInfo info{ shaderVisible, cpu, a_resource };
				if (a_floats) {
					rhi::UavClearFloat value{};
					std::memcpy(value.v, a_floats, sizeof(value.v));
					a_list.ClearUavFloat(info, value);
				} else {
					rhi::UavClearUint value{};
					std::memcpy(value.v, a_uints, sizeof(value.v));
					a_list.ClearUavUint(info, value);
				}
			};
			if (!image) {
				rhi::UavDesc desc{};
				desc.dimension = rhi::UavDim::Buffer;
				desc.buffer.kind = rhi::BufferViewKind::Raw;
				desc.buffer.firstElement = a_offset / 4;
				desc.buffer.numElements = static_cast<uint32_t>(a_size / 4);
				clear(desc);
				return;
			}
			const auto& shape = a_record.shape;
			for (uint32_t mip = a_range.baseMip; mip < a_range.baseMip + a_range.mipCount; ++mip) {
				rhi::UavDesc desc{};
				if (shape.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
					desc.dimension = rhi::UavDim::Texture3D;
					desc.texture3D.mipSlice = mip;
					desc.texture3D.firstWSlice = 0;
					desc.texture3D.wSize = shape.Depth(mip);
				} else if (shape.layers > 1) {
					desc.dimension = rhi::UavDim::Texture2DArray;
					desc.texture2DArray.mipSlice = mip;
					desc.texture2DArray.firstArraySlice = a_range.baseLayer;
					desc.texture2DArray.arraySize = a_range.layerCount;
					// desc{} zeroes only the union's first member, the buffer's.
					desc.texture2DArray.planeSlice = 0;
				} else {
					desc.dimension = rhi::UavDim::Texture2D;
					desc.texture2D.mipSlice = mip;
					desc.texture2D.planeSlice = 0;
				}
				clear(desc);
			}
		}

		/** @brief A Vulkan subresource range as BasicRHI's, with both planes of a depth-stencil range. */
		rhi::TextureSubresourceRange ToRhiRange(const VkImageSubresourceRange& a_range)
		{
			const uint32_t planes = (a_range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) && (a_range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) ? 2u : 1u;
			return { a_range.baseMipLevel, a_range.levelCount, a_range.baseArrayLayer, a_range.layerCount, 0, planes };
		}

		/** @brief The memory Map hands out. A DYNAMIC image maps its upload side. */
		NativeResource* CpuSide(NativeResource& a_record)
		{
			NativeResource* cpu = a_record.kind == NativeResource::Kind::Image ? a_record.upload.get() : &a_record;
			return cpu && cpu->hostVisible ? cpu : nullptr;
		}

		/** @brief Whether Map keeps a_record mapped for its whole life. Staging, readback and image memory is mapped per call. */
		bool MappedForLife(const NativeResource& a_record)
		{
			return a_record.kind == NativeResource::Kind::Buffer && a_record.hostVisible && !a_record.readback;
		}

		/**
		 * @brief An upload buffer's memory, mapped on first use and never unmapped. BufferContents reads a buffer's last mapping after
		 * Unmap, and the engine writes some constants after it, but vkUnmapMemory may take the address away (Mesa's drivers do).
		 * Upload memory is coherent, so nothing needs the Unmap. Null when the memory cannot be mapped.
		 */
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

		struct GraphWaits
		{
			std::atomic<uint64_t> count{ 0 };
			std::atomic<uint64_t> microseconds{ 0 };
		};

		GraphWaits& GetGraphWaits()
		{
			static GraphWaits waits;
			return waits;
		}

		/**
		 * @brief Before the CPU touches a buffer the graph imported, waits for graph work up to the last sealed frame boundary.
		 * A mid-frame wait must name only sealed work, since later work of the frame may be queued behind this thread.
		 * Buffers the graph never imported need no wait, since native draws take constants from captures.
		 */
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
			if (!sealed.Wait())
				return DXGI_ERROR_DEVICE_REMOVED;
			const auto us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
			auto& waits = GetGraphWaits();
			const uint64_t count = waits.count.fetch_add(1, std::memory_order_relaxed) + 1;
			const uint64_t total = waits.microseconds.fetch_add(us, std::memory_order_relaxed) + us;
			// Log the first few, then at powers of two.
			if (count <= 8 || std::has_single_bit(count))
				logger::info("[ORG native] CPU access waited {:.3f} ms for graph readers of a buffer (bind {:#x}, usage {}, {} bytes); {} waits so far, {:.1f} ms in all",
					us / 1000.0, a_record.bindFlags, static_cast<uint32_t>(a_record.d3dUsage), a_record.size, count, total / 1000.0);
			return S_OK;
		}

		/** @brief The UNORM twin of an sRGB format, since GenerateMips' scratch UAVs cannot be sRGB. */
		rhi::Format LinearTwin(rhi::Format a_format)
		{
			switch (a_format) {
			case rhi::Format::R8G8B8A8_UNorm_sRGB:
				return rhi::Format::R8G8B8A8_UNorm;
			case rhi::Format::B8G8R8A8_UNorm_sRGB:
				return rhi::Format::B8G8R8A8_UNorm;
			case rhi::Format::B8G8R8X8_UNorm_sRGB:
				return rhi::Format::B8G8R8X8_UNorm;
			default:
				return a_format;
			}
		}

		void ScratchBarrier(rhi::CommandList& a_list, const NativeResource& a_scratch, const Use& a_before, const Use& a_after)
		{
			rhi::TextureBarrier barrier{};
			barrier.texture = a_scratch.resource->GetHandle();
			barrier.range = { 0, a_scratch.shape.mips, 0, a_scratch.shape.layers, 0, 1 };
			barrier.beforeSync = a_before.sync;
			barrier.afterSync = a_after.sync;
			barrier.beforeAccess = a_before.access;
			barrier.afterAccess = a_after.access;
			barrier.beforeLayout = a_before.layout;
			barrier.afterLayout = a_after.layout;
			a_list.Barriers({ { &barrier, 1 }, {}, {} });
		}

		/**
		 * @brief GenerateMips with a compute shader in a UAV scratch texture, since BasicRHI has no blit and engine textures have no UAVs.
		 * sRGB textures are averaged in linear space. False, logged once per reason, when the mips cannot be built.
		 */
		bool GenerateMipsRhi(const std::shared_ptr<NativeResource>& a_record, bool& a_routed)
		{
			const Shape& shape = a_record->shape;
			const auto refuse = [&](std::atomic_flag& a_logged, const char* a_why) {
				if (!a_logged.test_and_set())
					logger::warn("[ORG native] GenerateMips on \"{}\": {}; its mips stay as they are (logged once)", a_record->name, a_why);
				return false;
			};
			if (shape.dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
				static std::atomic_flag logged;
				return refuse(logged, "native mode builds mip chains of 2D textures, arrays and cubes only");
			}
			if (shape.blocks) {
				static std::atomic_flag logged;
				return refuse(logged, "a block-compressed texture has no mip chain to build");
			}
			const bool array = shape.layers > 1;
			const auto& program = array ? g_device->mipsArray : g_device->mips2D;
			if (!program) {
				static std::atomic_flag logged;
				return refuse(logged, "the GenerateMips compute shader is not loaded");
			}
			const rhi::Format format = LinearTwin(shape.format);
			if (!a_record->mipScratch) {
				rhi::FormatSupport support{};
				if (g_device->Rhi().QueryFormatSupport(format, support) != rhi::Result::Ok || !(support.usage & rhi::FU_UnorderedAccess) || support.srvSwizzle) {
					static std::atomic_flag logged;
					return refuse(logged, "its format takes no unordered access view, which the compute shader writes");
				}
				a_record->mipScratch = g_device->MakeMipScratch(*a_record, format);
				if (!a_record->mipScratch) {
					static std::atomic_flag logged;
					return refuse(logged, "its scratch texture could not be made");
				}
			}
			const auto scratch = a_record->mipScratch;
			const auto scratchHandle = scratch->resource->GetHandle();
			const uint32_t mips = shape.mips, layers = shape.layers;
			const uint32_t flags = format != shape.format ? 1u : 0u;  // GenerateMips.hlsl's sRGB bit
			const Use common{ scratch.get(), {} };
			const Use copyDest{ scratch.get(), {}, rhi::ResourceLayout::CopyDest, rhi::ResourceAccessType::CopyDest, rhi::ResourceSyncState::Copy };
			const Use copySource{ scratch.get(), {}, rhi::ResourceLayout::CopySource, rhi::ResourceAccessType::CopySource, rhi::ResourceSyncState::Copy };
			const Use unordered{ scratch.get(), {}, rhi::ResourceLayout::UnorderedAccess, rhi::ResourceAccessType::UnorderedAccess, rhi::ResourceSyncState::ComputeShading };
			const std::array uses{ CopySource(*a_record, { 0, 1, 0, layers, 0, 1 }), CopyDest(*a_record, { 1, mips - 1, 0, layers, 0, 1 }) };
			const auto record = [&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, std::span<const rhi::Resource> a_handles) {
				const auto image = a_handles[0].GetHandle();
				const auto copy = [&](rhi::ResourceHandle a_to, rhi::ResourceHandle a_from, uint32_t a_mip, uint32_t a_layer) {
					rhi::TextureCopyRegion to{};
					to.texture = a_to;
					to.mip = a_mip;
					to.arraySlice = a_layer;
					to.width = shape.Width(a_mip);
					to.height = shape.Height(a_mip);
					rhi::TextureCopyRegion from = to;
					from.texture = a_from;
					a_list.CopyTextureRegion(to, from);
				};
				ScratchBarrier(a_list, *scratch, common, copyDest);
				for (uint32_t layer = 0; layer < layers; ++layer)
					copy(scratchHandle, image, 0, layer);
				ScratchBarrier(a_list, *scratch, copyDest, unordered);
				// The shader reads the scratch mips' UAVs by index from the bound heap.
				const uint32_t first = a_descriptors.uavShaderVisible.index;
				for (uint32_t mip = 0; mip < mips; ++mip) {
					rhi::UavDesc desc{};
					desc.formatOverride = format;
					if (array) {
						desc.dimension = rhi::UavDim::Texture2DArray;
						desc.texture2DArray.mipSlice = mip;
						desc.texture2DArray.firstArraySlice = 0;
						desc.texture2DArray.arraySize = layers;
						desc.texture2DArray.planeSlice = 0;
					} else {
						desc.dimension = rhi::UavDim::Texture2D;
						desc.texture2D.mipSlice = mip;
						desc.texture2D.planeSlice = 0;
					}
					(void)g_device->Rhi().CreateUnorderedAccessView({ a_descriptors.uavShaderVisible.heap, first + mip }, scratchHandle, desc);
				}
				a_list.BindLayout(program->layout->GetHandle());
				a_list.BindPipeline(program->CurrentPipeline());
				for (uint32_t mip = 1; mip < mips; ++mip) {
					// The previous dispatch wrote this one's source.
					if (mip > 1)
						ScratchBarrier(a_list, *scratch, unordered, unordered);
					const std::array<uint32_t, 7> constants{ first + mip - 1, first + mip, shape.Width(mip - 1), shape.Height(mip - 1), shape.Width(mip), shape.Height(mip),
						flags };
					a_list.PushConstants(rhi::ShaderStage::Compute, 0, 0, 0, static_cast<uint32_t>(constants.size()), constants.data());
					a_list.Dispatch((shape.Width(mip) + 7) / 8, (shape.Height(mip) + 7) / 8, layers);
				}
				ScratchBarrier(a_list, *scratch, unordered, copySource);
				for (uint32_t mip = 1; mip < mips; ++mip)
					for (uint32_t layer = 0; layer < layers; ++layer)
						copy(image, scratchHandle, mip, layer);
				ScratchBarrier(a_list, *scratch, copySource, common);
			};
			return RunOp("generate mips " + a_record->name, uses, record, { a_record, scratch }, &a_routed) != 0;
		}

		/** @brief Logs once per operation that it named a streamed texture's shell, which has no storage. */
		void RefuseShell(std::atomic_flag& a_logged, const char* a_operation, const NativeResource& a_shell)
		{
			if (!a_logged.test_and_set())
				logger::error("[ORG native] {} \"{}\", a streamed texture: it has no storage of its own, so that is not done (logged once)", a_operation,
					a_shell.debugName.empty() ? a_shell.name : a_shell.debugName);
		}

		/** @brief A shell's window for a copy that reads it. */
		struct ShellWindow
		{
			std::shared_ptr<NativeResource> record;  // null when it has none, or none that is an image
			uint32_t shellMips = 1;
			uint32_t missing = 0;  // the shell's first levels, which the window does not hold
		};

		ShellWindow ReadWindow(NativeResource& a_shell, ID3D11Resource* a_texture)
		{
			ShellWindow window;
			window.record = WindowOf(a_shell);
			if (window.record && window.record->kind != NativeResource::Kind::Image)
				window.record = nullptr;
			// Every shell is a 2D texture (CreateStreamShell).
			winrt::com_ptr<ID3D11Texture2D> texture;
			if (!window.record || FAILED(a_texture->QueryInterface(IID_PPV_ARGS(texture.put()))))
				return {};
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			window.shellMips = (std::max)(desc.MipLevels, 1u);
			window.missing = window.shellMips > window.record->shape.mips ? window.shellMips - window.record->shape.mips : 0;
			return window;
		}

		/** @brief The image subresources an RTV, DSV or UAV covers. */
		template <class ViewDesc>
		VkImageSubresourceRange ViewRange(const ViewDesc& a_desc, const Shape& a_shape, VkImageAspectFlags a_aspects)
		{
			VkImageSubresourceRange range{ a_aspects, 0, 1, 0, a_shape.layers };
			// RTVs and UAVs number BUFFER 1 and textures from 2, and DSVs have no buffer. After the shift all three number TEXTURE1D 1,
			// TEXTURE1DARRAY 2, TEXTURE2D 3, TEXTURE2DARRAY 4, TEXTURE2DMS 5, TEXTURE2DMSARRAY 6 and TEXTURE3D 7, as far as each has them.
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
						// The mip's slices are no array layers, so a view of some of them covers them all.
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

		/** @brief A buffer UAV's byte range. */
		bool UavBytes(const NativeResource& a_record, const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc, VkDeviceSize& a_offset, VkDeviceSize& a_size)
		{
			if (a_desc.ViewDimension != D3D11_UAV_DIMENSION_BUFFER)
				return false;
			uint32_t element = 4;
			if (a_desc.Format == DXGI_FORMAT_UNKNOWN)
				element = (std::max)(a_record.bufferDesc.StructureByteStride, 4u);
			else if (!(a_desc.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW))
				element = (std::max)(rhi::helpers::BytesPerBlock(rhi::helpers::ToRHI(a_desc.Format)), 4u);
			a_offset = VkDeviceSize(a_desc.Buffer.FirstElement) * element;
			a_size = VkDeviceSize(a_desc.Buffer.NumElements) * element;
			if (a_offset >= a_record.size)
				return false;
			a_size = (std::min)(a_size, a_record.size - a_offset) & ~VkDeviceSize(3);
			return a_size != 0;
		}

		/** @brief A UAV clear of the view's subresources or buffer range. */
		void ClearUnorderedAccess(ID3D11UnorderedAccessView* a_view, const VkClearColorValue& a_value, const char* a_operation, bool a_float)
		{
			const auto record = Resolve(a_view);
			if (!record) {
				static std::atomic_flag logged;
				Unknown(logged, a_operation, a_view);
				return;
			}
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			a_view->GetDesc(&desc);
			rhi::TextureSubresourceRange range{};
			VkDeviceSize offset = 0, size = 0;
			if (record->kind == NativeResource::Kind::Image)
				range = ToRhiRange(ViewRange(desc, record->shape, VK_IMAGE_ASPECT_COLOR_BIT));
			else if (record->kind != NativeResource::Kind::Buffer || !UavBytes(*record, desc, offset, size))
				return;
			const std::array uses{ UnorderedUse(*record, range) };
			bool routed = false;
			RunOp(
				std::string(a_float ? "clear (float) " : "clear (uint) ") + record->name, uses,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, std::span<const rhi::Resource> a_handles) {
					ClearUnorderedRhi(a_list, a_descriptors, *record, a_handles[0], range, offset, size, a_value.uint32, a_float ? a_value.float32 : nullptr);
				},
				{ record }, &routed);
			NoteRun(a_operation, *record, routed);
		}

		/** @brief The context's ID3DUserDefinedAnnotation. Native mode has no D3D11 capture tool, so it records nothing. */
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

		/** @brief Answers D3D11 feature queries as a feature level 11.1 device would. Other features are refused and logged once. */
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
					data->OutFormatSupport2 = (FormatSupportOf(data->InFormat) & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) ?
					                              D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE :
					                              0;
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

		/** @brief The native record behind a resource or view handle, or null. */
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
			winrt::com_ptr<ID3D11ShaderResourceView> window;
			{
				std::lock_guard guard(a_shell.windowLock);
				window = a_shell.window;
			}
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
			static constexpr uint32_t kZeroWords[4]{};
			switch (a_work.way) {
			case ZeroWay::Depth:
				ClearImageRhi(a_list, a_descriptors, a_record, handle, range, nullptr, true, true, (a_record.shape.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0, 0.0f, 0);
				break;
			case ZeroWay::Color:
				ClearImageRhi(a_list, a_descriptors, a_record, handle, range, kZero, false, false, false, 0.0f, 0);
				break;
			case ZeroWay::Unordered:
				ClearUnorderedRhi(a_list, a_descriptors, a_record, a_texture, range, 0, 0, kZeroWords, nullptr);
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

		HRESULT ContextMap(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out)
		{
			if (!a_out)
				return E_INVALIDARG;
			*a_out = {};
			const auto record = Resolve(a_resource);
			if (!record) {
				static std::atomic_flag logged;
				Unknown(logged, "Map", a_resource);
				return E_INVALIDARG;
			}
			NativeResource* cpu = CpuSide(*record);
			if (!cpu) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::warn("[ORG native] Map on \"{}\", which has no CPU access (DEFAULT usage); refused as D3D11 does (logged once)", record->name);
				return E_INVALIDARG;
			}
			if (cpu->kind == NativeResource::Kind::Staging && a_subresource >= cpu->layout.size())
				return E_INVALIDARG;
			if (a_type != D3D11_MAP_READ)
				MarkWritten(*record);
			// A read waits for the GPU's writes and a write for its reads. NO_OVERWRITE promises not to touch what is in use.
			// DYNAMIC buffers are not renamed.
			if (a_type != D3D11_MAP_WRITE_NO_OVERWRITE) {
				const uint64_t use = cpu->lastUse.load(std::memory_order_acquire);
				if (!g_device->immediate.Done(use)) {
					if (a_flags & D3D11_MAP_FLAG_DO_NOT_WAIT)
						return DXGI_ERROR_WAS_STILL_DRAWING;
					if (!g_device->immediate.Wait(use))
						return DXGI_ERROR_DEVICE_REMOVED;
				}
				if (const HRESULT graph = WaitGraphReaders(*cpu, (a_flags & D3D11_MAP_FLAG_DO_NOT_WAIT) != 0); FAILED(graph))
					return graph;
			}
			// The copy is done by now, so the staging texels can be rebuilt from the planes.
			if (cpu->kind == NativeResource::Kind::Staging && a_type != D3D11_MAP_WRITE_NO_OVERWRITE)
				UnpackStagingIfNewer(*cpu);
			void* data = nullptr;
			if (MappedForLife(*record))
				data = MapForLife(*record);
			else
				cpu->resource->Map(&data);
			if (!data)
				return E_FAIL;
			if (cpu->kind == NativeResource::Kind::Staging) {
				const auto& entry = cpu->layout[a_subresource];
				a_out->pData = static_cast<std::byte*>(data) + entry.offset;
				a_out->RowPitch = entry.rowPitch;
				a_out->DepthPitch = entry.depthPitch;
			} else {
				a_out->pData = data;
				a_out->RowPitch = a_out->DepthPitch = static_cast<UINT>(cpu->size);
			}
			return S_OK;
		}

		void ContextUnmap(ID3D11Resource* a_resource, UINT a_subresource)
		{
			const auto record = Resolve(a_resource);
			if (!record)
				return;
			NativeResource* cpu = CpuSide(*record);
			if (!cpu || MappedForLife(*record))
				return;
			// Readback memory flushes nothing back. Upload memory flushes what the CPU wrote.
			cpu->resource->Unmap(0, cpu->readback ? 0 : cpu->size);
			// A DYNAMIC texture's written subresource goes to the image now, in the context's order.
			if (record->kind == NativeResource::Kind::Image && record->upload && a_subresource < record->shape.Subresources()) {
				const auto image = record;
				const auto upload = record->upload;
				bool recorded = false, routed = false;
				CopyRhi("unmap (dynamic upload) " + image->name, image, upload, false, a_subresource, 0, 0, 0, a_subresource, nullptr, recorded, &routed);
				NoteRun("Unmap (dynamic upload)", *image, routed);
			}
		}

		void ContextUpdateSubresource(ID3D11Resource* a_resource, UINT a_subresource, const D3D11_BOX* a_box, const void* a_data, UINT a_rowPitch, UINT a_depthPitch)
		{
			if (!a_data)
				return;
			const auto record = Resolve(a_resource);
			if (!record) {
				static std::atomic_flag logged;
				Unknown(logged, "UpdateSubresource", a_resource);
				return;
			}
			if (record->kind == NativeResource::Kind::Shell) {
				static std::atomic_flag logged;
				RefuseShell(logged, "UpdateSubresource into", *record);
				return;
			}
			// Image updates are noted where they run, in NoteRun.
			if (record->kind != NativeResource::Kind::Image)
				MarkWritten(*record);
			if (record->kind == NativeResource::Kind::Buffer) {
				const uint64_t from = a_box ? a_box->left : 0;
				const uint64_t size = a_box ? a_box->right - a_box->left : record->size;
				if (!size || from + size > record->size)
					return;
				// Write directly when the GPU is done with the buffer, else through an upload buffer in the context's order.
				if (record->hostVisible && !record->readback && g_device->immediate.Done(record->lastUse.load(std::memory_order_acquire)) &&
					WaitGraphReaders(*record, false) == S_OK) {
					void* data = nullptr;
					record->resource->Map(&data);
					if (data) {
						std::memcpy(static_cast<std::byte*>(data) + from, a_data, size);
						record->resource->Unmap(from, size);
					}
					return;
				}
				NoteRaw("UpdateSubresource (buffer)", *record);
				auto upload = g_device->MakeUpload(size);
				if (!upload)
					return;
				void* data = nullptr;
				upload->resource->Map(&data);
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
			if (a_subresource >= shape.Subresources())
				return;
			const uint32_t mip = a_subresource % shape.mips;
			const VkOffset3D at = a_box ? VkOffset3D{ static_cast<int32_t>(a_box->left), static_cast<int32_t>(a_box->top), static_cast<int32_t>(a_box->front) } :
			                              VkOffset3D{ 0, 0, 0 };
			const VkExtent3D extent = a_box ? VkExtent3D{ a_box->right - a_box->left, a_box->bottom - a_box->top, a_box->back - a_box->front } : MipExtent(shape, mip);
			if (!extent.width || !extent.height || !extent.depth)
				return;
			const uint32_t rows = shape.Rows(extent.height);
			const uint32_t rowBytes = shape.RowBytes(extent.width);
			const uint32_t rowPitch = (rowBytes + 255u) & ~255u;
			const auto writeRows = [&](std::byte* a_base) {
				for (uint32_t z = 0; z < extent.depth; ++z)
					for (uint32_t row = 0; row < rows; ++row)
						std::memcpy(a_base + (uint64_t(z) * rows + row) * rowPitch, static_cast<const std::byte*>(a_data) + size_t(z) * a_depthPitch + size_t(row) * a_rowPitch,
							rowBytes);
			};
			if (record->kind == NativeResource::Kind::Staging) {
				if (!g_device->immediate.Wait(record->lastUse.load(std::memory_order_acquire)))
					return;
				UnpackStagingIfNewer(*record);
				void* data = nullptr;
				record->resource->Map(&data);
				if (!data)
					return;
				const auto& entry = record->layout[a_subresource];
				const uint32_t block = shape.BlockSize();
				for (uint32_t z = 0; z < extent.depth; ++z)
					for (uint32_t row = 0; row < rows; ++row)
						std::memcpy(static_cast<std::byte*>(data) + entry.offset + uint64_t(at.z + z) * entry.depthPitch + uint64_t(at.y / block + row) * entry.rowPitch +
										uint64_t(at.x / block) * shape.blockBytes,
							static_cast<const std::byte*>(a_data) + size_t(z) * a_depthPitch + size_t(row) * a_rowPitch, rowBytes);
				record->resource->Unmap(0, record->size);
				return;
			}
			NoteWrite(*record);
			// D3D11 takes no box for depth-stencil, so the whole subresource is split into the two planes.
			if (const uint32_t texel = StencilTexelBytes(shape)) {
				const uint32_t width = shape.Width(mip), height = shape.Height(mip);
				const uint32_t depthPitch = (width * 4u + 255u) & ~255u, stencilPitch = (width + 255u) & ~255u;
				const uint64_t stencilOffset = (uint64_t(depthPitch) * height + 511) & ~uint64_t(511);
				auto planes = g_device->MakeUpload(stencilOffset + uint64_t(stencilPitch) * height);
				if (!planes)
					return;
				void* mapped = nullptr;
				planes->resource->Map(&mapped);
				if (!mapped)
					return;
				auto* base = static_cast<std::byte*>(mapped);
				// Packing only reads the D3D11 texels, so the cast is safe.
				RepackDepthStencil(false, texel, DepthPlaneFloat(*record), const_cast<std::byte*>(static_cast<const std::byte*>(a_data)), a_rowPitch, base, depthPitch,
					base + stencilOffset, stencilPitch, width, height);
				planes->resource->Unmap(0, planes->size);
				bool routed = false;
				const std::array uses{ CopySource(*planes, {}), CopyDest(*record, SubresourceOf(*record, a_subresource)) };
				RunOp(
					"update depth-stencil " + record->name, uses,
					[&](rhi::CommandList& a_list, const Immediate::Descriptors&, std::span<const rhi::Resource> a_handles) {
						rhi::BufferTextureCopyFootprint copy{};
						copy.texture = a_handles[1].GetHandle();
						copy.buffer = a_handles[0].GetHandle();
						copy.mip = mip;
						copy.arraySlice = a_subresource / shape.mips;
						copy.footprint = { 0, depthPitch, width, height, 1 };
						copy.plane = 0;
						a_list.CopyBufferToTexture(copy);
						copy.footprint = { stencilOffset, stencilPitch, width, height, 1 };
						copy.plane = 1;
						a_list.CopyBufferToTexture(copy);
					},
					{ planes, record }, &routed);
				NoteRun("UpdateSubresource (texture)", *record, routed);
				return;
			}
			auto upload = g_device->MakeUpload(uint64_t(rowPitch) * rows * extent.depth);
			if (!upload)
				return;
			void* data = nullptr;
			upload->resource->Map(&data);
			if (!data)
				return;
			writeRows(static_cast<std::byte*>(data));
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
					copy.x = static_cast<uint32_t>(at.x);
					copy.y = static_cast<uint32_t>(at.y);
					copy.z = static_cast<uint32_t>(at.z);
					copy.footprint = { 0, rowPitch, FootprintExtent(shape, extent.width), FootprintExtent(shape, extent.height), extent.depth };
					a_list.CopyBufferToTexture(copy);
				},
				{ upload, record }, &routed);
			NoteRun("UpdateSubresource (texture)", *record, routed);
		}

		void ContextCopySubresourceRegion(ID3D11Resource* a_destination, UINT a_destinationSub, UINT a_x, UINT a_y, UINT a_z, ID3D11Resource* a_source,
			UINT a_sourceSub, const D3D11_BOX* a_box)
		{
			const auto destination = Resolve(a_destination);
			auto source = Resolve(a_source);
			if (!destination || !source) {
				static std::atomic_flag logged;
				Unknown(logged, "CopySubresourceRegion", destination ? static_cast<const void*>(a_source) : a_destination);
				return;
			}
			if (destination->kind == NativeResource::Kind::Shell) {
				static std::atomic_flag logged;
				RefuseShell(logged, "CopySubresourceRegion into", *destination);
				return;
			}
			if (source->kind == NativeResource::Kind::Shell) {
				const auto window = ReadWindow(*source, a_source);
				if (!window.record || a_sourceSub % window.shellMips < window.missing) {
					static std::atomic_flag logged;
					RefuseShell(logged, "CopySubresourceRegion of a level not loaded from", *source);
					return;
				}
				a_sourceSub = a_sourceSub % window.shellMips - window.missing + a_sourceSub / window.shellMips * window.record->shape.mips;
				source = window.record;
			}
			// D3D11's runtime drops a copy onto itself, and Vulkan copies must not overlap.
			if (destination == source && a_destinationSub == a_sourceSub)
				return;
			NoteWrite(*destination);
			bool recorded = false, routed = false;
			CopyRhi("copy region " + source->name + " to " + destination->name, destination, source, false, a_destinationSub, a_x, a_y, a_z, a_sourceSub, a_box, recorded,
				&routed);
			NoteRun("CopySubresourceRegion", *destination, routed);
			if (!recorded) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::warn("[ORG native] CopySubresourceRegion from \"{}\" to \"{}\" is not a copy native mode makes (logged once)", source->name, destination->name);
			}
		}

		void ContextCopyResource(ID3D11Resource* a_destination, ID3D11Resource* a_source)
		{
			const auto destination = Resolve(a_destination);
			auto source = Resolve(a_source);
			if (!destination || !source) {
				static std::atomic_flag logged;
				Unknown(logged, "CopyResource", destination ? static_cast<const void*>(a_source) : a_destination);
				return;
			}
			if (destination->kind == NativeResource::Kind::Shell) {
				static std::atomic_flag logged;
				RefuseShell(logged, "CopyResource into", *destination);
				return;
			}
			if (source->kind == NativeResource::Kind::Shell) {
				const auto window = ReadWindow(*source, a_source);
				if (!window.record || window.missing) {
					static std::atomic_flag logged;
					RefuseShell(logged, "CopyResource of levels not loaded from", *source);
					if (!window.record)
						return;
					// What is loaded still goes to its place.
					for (uint32_t sub = 0; sub < window.record->shape.Subresources(); ++sub) {
						const uint32_t level = sub % window.record->shape.mips + window.missing, layer = sub / window.record->shape.mips;
						ContextCopySubresourceRegion(a_destination, level + layer * window.shellMips, 0, 0, 0, a_source, level + layer * window.shellMips, nullptr);
					}
					return;
				}
				source = window.record;
			}
			// D3D11's runtime drops a copy onto itself.
			if (destination == source)
				return;
			NoteWrite(*destination);
			// The skeleton's static copy pass takes this copy on the graph.
			if (Skeleton::Sites::TakeContextCopy(a_destination, a_source)) {
				MarkWritten(*destination);
				return;
			}
			// Diagnostic for a main depth copy the skeleton did not take. Logged once.
			if (destination->name == "Engine::Depth::kPOST_ZPREPASS_COPY") {
				static std::atomic_flag loggedDepthCopy;
				if (!loggedDepthCopy.test_and_set())
					logger::warn("[ORG native] the main depth's copy reached the native context untaken (in a run: {}; destination {}, source {})", FrameAnchors::InRun(),
						static_cast<const void*>(a_destination), static_cast<const void*>(a_source));
			}
			bool recorded = false, routed = false;
			CopyRhi("copy " + source->name + " to " + destination->name, destination, source, true, 0, 0, 0, 0, 0, nullptr, recorded, &routed);
			NoteRun("CopyResource", *destination, routed);
			if (!recorded) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::warn("[ORG native] CopyResource from \"{}\" to \"{}\" is not a copy native mode makes (logged once)", source->name, destination->name);
			}
		}

		void ContextGenerateMips(ID3D11ShaderResourceView* a_view)
		{
			const auto record = Resolve(a_view);
			if (!record || record->kind != NativeResource::Kind::Image) {
				static std::atomic_flag logged;
				Unknown(logged, "GenerateMips", a_view);
				return;
			}
			NoteWrite(*record);
			const Shape& shape = record->shape;
			if (shape.mips < 2 || shape.aspects != VK_IMAGE_ASPECT_COLOR_BIT)
				return;
			bool routed = false;
			if (GenerateMipsRhi(record, routed))
				NoteRun("GenerateMips", *record, routed);
		}

		void ContextClearRenderTargetView(ID3D11RenderTargetView* a_view, const FLOAT a_color[4])
		{
			const auto record = Resolve(a_view);
			if (!record || record->kind != NativeResource::Kind::Image || !a_color) {
				static std::atomic_flag logged;
				Unknown(logged, "ClearRenderTargetView", a_view);
				return;
			}
			// The skeleton's static clear pass takes this clear on the graph.
			if (Skeleton::Sites::TakeContextColourClear(a_view, a_color)) {
				MarkWritten(*record);
				return;
			}
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			a_view->GetDesc(&desc);
			const auto range = ToRhiRange(ViewRange(desc, record->shape, VK_IMAGE_ASPECT_COLOR_BIT));
			const std::array<float, 4> color{ a_color[0], a_color[1], a_color[2], a_color[3] };
			const std::array uses{ ClearUse(*record, range, false) };
			bool routed = false;
			RunOp(
				"clear " + record->name, uses,
				[&](rhi::CommandList& a_list, const Immediate::Descriptors& a_descriptors, std::span<const rhi::Resource> a_handles) {
					ClearImageRhi(a_list, a_descriptors, *record, a_handles[0].GetHandle(), range, color.data(), false, false, false, 0.0f, 0);
				},
				{ record }, &routed);
			NoteRun("ClearRenderTargetView", *record, routed);
		}

		void ContextClearUnorderedAccessViewUint(ID3D11UnorderedAccessView* a_view, const UINT a_values[4])
		{
			if (!a_values)
				return;
			VkClearColorValue value{};
			std::memcpy(value.uint32, a_values, sizeof(value.uint32));
			ClearUnorderedAccess(a_view, value, "ClearUnorderedAccessViewUint", false);
		}

		void ContextClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView* a_view, const FLOAT a_values[4])
		{
			if (!a_values)
				return;
			VkClearColorValue value{};
			std::memcpy(value.float32, a_values, sizeof(value.float32));
			ClearUnorderedAccess(a_view, value, "ClearUnorderedAccessViewFloat", true);
		}

		void ContextClearDepthStencilView(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil)
		{
			const auto record = Resolve(a_view);
			if (!record || record->kind != NativeResource::Kind::Image) {
				static std::atomic_flag logged;
				Unknown(logged, "ClearDepthStencilView", a_view);
				return;
			}
			// The skeleton's static clear pass takes this clear on the graph.
			if (Skeleton::Sites::TakeContextDepthClear(a_view, a_flags, a_depth, a_stencil)) {
				MarkWritten(*record);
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

		// ---- Queries ---------------------------------------------------------------------------------------------------------

		/**
		 * @brief The engine's occlusion queries are detoured and measure nothing here. CS's own D3D11 timers still end queries at setup
		 * and in menus; they get the answers below.
		 */
		void ContextEnd(ID3D11Asynchronous*) {}

		/** @brief Answers at once with zeros, so a reader that polls never waits: occlusion says hidden, timestamps are disjoint. */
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
			static Annotation* s_annotation = new Annotation();  // kept for the process, as the context is
			return s_annotation->QueryInterface(a_riid, a_out);
		}

		void NativeState::LoadMipPrograms()
		{
			mips2D = ComputeProgram::Load(Rhi(), ComputeProgram::GenerateMips(false));
			mipsArray = ComputeProgram::Load(Rhi(), ComputeProgram::GenerateMips(true));
			logger::info("[ORG native] GenerateMips: the context builds mip chains with a compute shader ({}2D textures, {}arrays and cubes)",
				mips2D ? "" : "not for ", mipsArray ? "" : "not for ");
		}

		std::shared_ptr<NativeResource> NativeState::MakeMipScratch(const NativeResource& a_image, rhi::Format a_format)
		{
			const auto& shape = a_image.shape;
			auto record = std::make_shared<NativeResource>();
			record->name = a_image.name + " (mip scratch)";
			record->kind = NativeResource::Kind::Image;
			record->shape = shape;
			record->shape.format = record->shape.viewFormat = a_format;
			rhi::ResourceDesc desc{};
			desc.contentLifetime = rhi::ContentLifetime::Persistent;
			desc.type = rhi::ResourceType::Texture2D;
			desc.heapType = rhi::HeapType::DeviceLocal;
			desc.resourceFlags = rhi::RF_AllowUnorderedAccess;
			desc.debugName = record->name.c_str();
			desc.texture.format = a_format;
			desc.texture.width = shape.width;
			desc.texture.height = shape.height;
			desc.texture.depthOrLayers = static_cast<uint16_t>(shape.layers);
			desc.texture.mipLevels = static_cast<uint16_t>(shape.mips);
			desc.texture.sampleCount = 1;
			if (Rhi().CreateCommittedResource(desc, record->resource) != rhi::Result::Ok || !record->resource)
				return nullptr;
			const rhi::TextureSubresourceRange all{ 0, shape.mips, 0, shape.layers, 0, 1 };
			const auto handle = record->resource->GetHandle();
			NativeResource* const used[] = { record.get() };
			const auto initialize = [&](rhi::CommandList& a_list, const Immediate::Descriptors&) {
				RecordInitialize(a_list, handle, all, {}, {}, rhi::ResourceLayout::Common, rhi::ResourceAccessType::Common);
			};
			return immediate.RunUntracked("mip scratch " + a_image.name, initialize, {}, used) ? record : nullptr;
		}
	}

	void OnShaderCompilerReady()
	{
		if (g_device)
			g_device->LoadMipPrograms();
	}
}
