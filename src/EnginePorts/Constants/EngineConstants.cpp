
#include "EnginePorts/Constants/EngineConstants.h"
#include "RenderGraph/Fatal.h"

#include "RenderGraph/Frame/TapErrors.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Align.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace RenderGraph::Engine::Constants
{
	namespace
	{
		// A frame's uploads mostly fit in one region.
		constexpr std::uint32_t kRegionBytes = 256u << 10;
		// A shader may read each upload through a constant buffer view.
		constexpr std::uint32_t kAlignment = org::ConstantViews::kAlignment;
		// D3D11 constant buffers are whole rows.
		constexpr std::uint32_t kRowBytes = 16;
		// D3D11's 4096 constants.
		constexpr std::size_t kMaxUploadBytes = 4096 * kRowBytes;
		// The engine's constant buffer pointers, as CreateConstantBufferPools lays them out. Slot 0 of each size-class pool is never made.
		constexpr std::uint32_t kEngineBlockSlots = 146;

		ID3D11Buffer* const* EngineBlock()
		{
			static REL::Relocation<ID3D11Buffer**> block{ REL::RelocationID(524753, 411369) };
			return block.get();
		}

		/** @brief The staging regions the frame's uploads lie in. They are put in the last one, front to back. Render owner. */
		struct FrameUploads
		{
			std::vector<RenderGraph::Staging> regions;
			std::uint32_t used = 0;  // of the last region
		};

		FrameUploads& Uploads()
		{
			// Never destroyed, since the arena may be gone by then.
			static auto* const uploads = new FrameUploads;
			return *uploads;
		}

		/**
		* @brief The engine's pool buffers, each a block of memory that every map of it gives out. Runs on whichever thread drives the immediate
		* context, under Renderer::Lock.
		*/
		class EnginePools
		{
		public:
			static EnginePools& Get()
			{
				// Never destroyed, since the engine may map during shutdown.
				static EnginePools* pools = new EnginePools;
				return *pools;
			}

			bool Map(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, D3D11_MAPPED_SUBRESOURCE* a_out)
			{
				if (a_subresource != 0)
					return false;
				Pool* pool = Find(a_resource);
				if (!pool) {
					if (!built.load(std::memory_order_acquire) && InEngineBlock(a_resource))
						RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::EngineWork, RenderGraph::Frame::SegmentId::Count,
							"the engine mapped a pool constant buffer before the pools exist, so the map reached the native context");
					return false;
				}
				if (a_type != D3D11_MAP_WRITE_DISCARD && a_type != D3D11_MAP_WRITE_NO_OVERWRITE)
					RenderGraph::Fatal("engine constants", fmt::format("the engine mapped a pool constant buffer with map type {}, which CS does not answer", static_cast<int>(a_type)));
				pool->mapped = true;
				a_out->pData = pool->memory.get();
				a_out->RowPitch = a_out->DepthPitch = pool->byteWidth;
				return true;
			}

			/** @brief Only for a map this answered, so a map made before the pools were taken over goes on to the context. */
			bool Unmap(ID3D11Resource* a_resource, UINT a_subresource)
			{
				if (a_subresource != 0)
					return false;
				Pool* pool = Find(a_resource);
				if (!pool || !pool->mapped)
					return false;
				pool->mapped = false;
				return true;
			}

		private:
			struct Pool
			{
				const void* key = nullptr;
				std::uint32_t byteWidth = 0;
				bool mapped = false;
				std::unique_ptr<std::byte[]> memory;
			};

			/** @brief For before the index exists. */
			static bool InEngineBlock(const ID3D11Resource* a_resource)
			{
				return a_resource && std::ranges::contains(std::span(EngineBlock(), kEngineBlockSlots), a_resource);
			}

			/** @brief Null for any other resource. The pools exist before the first frame, so the index is built once. */
			Pool* Find(const ID3D11Resource* a_resource)
			{
				if (!built.load(std::memory_order_acquire) && !Build())
					return nullptr;
				const auto it = std::ranges::lower_bound(pools, static_cast<const void*>(a_resource), {}, &Pool::key);
				return it != pools.end() && it->key == a_resource ? &*it : nullptr;
			}

			bool Build()
			{
				std::scoped_lock lock(buildMutex);
				if (built.load(std::memory_order_relaxed))
					return true;
				ID3D11Buffer* const* block = EngineBlock();
				// The instance-group buffer is the last the engine makes.
				if (!block[kEngineBlockSlots - 1])
					return false;
				std::vector<Pool> made;
				made.reserve(kEngineBlockSlots);
				for (std::uint32_t i = 0; i < kEngineBlockSlots; ++i) {
					ID3D11Buffer* buffer = block[i];
					if (!buffer)
						continue;
					D3D11_BUFFER_DESC desc{};
					buffer->GetDesc(&desc);
					if (desc.Usage != D3D11_USAGE_DYNAMIC || !desc.ByteWidth)
						RenderGraph::Fatal("engine constants", fmt::format("the engine's pool constant buffer {} is not a dynamic buffer", i));
					Pool pool;
					pool.key = buffer;
					pool.byteWidth = desc.ByteWidth;
					pool.memory = std::make_unique<std::byte[]>(desc.ByteWidth);
					made.push_back(std::move(pool));
				}
				std::ranges::sort(made, {}, &Pool::key);
				pools = std::move(made);
				built.store(true, std::memory_order_release);
				logger::info("[ORG] engine constants: the engine's {} pool constant buffers are answered from CS memory", pools.size());
				return true;
			}

			std::mutex buildMutex;
			std::atomic<bool> built{ false };
			std::vector<Pool> pools;  // sorted by key, fixed once built
		};

	}

	bool MapPool(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, D3D11_MAPPED_SUBRESOURCE* a_out)
	{
		return EnginePools::Get().Map(a_resource, a_subresource, a_type, a_out);
	}

	bool UnmapPool(ID3D11Resource* a_resource, UINT a_subresource) { return EnginePools::Get().Unmap(a_resource, a_subresource); }

	bool Active() { return RenderGraphRuntime::Get().IsActive(); }

	Location Upload(std::span<const std::byte> a_bytes)
	{
		if (!Active() || !FrameAnchors::IsRenderOwner() || a_bytes.empty() || a_bytes.size() > kMaxUploadBytes)
			return {};
		const auto size = static_cast<std::uint32_t>(Util::AlignUp<std::size_t>(a_bytes.size(), kRowBytes));
		auto& uploads = Uploads();
		auto offset = Util::AlignUp(uploads.used, kAlignment);
		if (uploads.regions.empty() || offset + size > uploads.regions.back()->size) {
			uploads.regions.push_back(RenderGraph::AcquireStaging("engine constants", (std::max)(kRegionBytes, size)));
			offset = 0;
		}
		uploads.used = offset + size;
		const auto& region = *uploads.regions.back();
		auto* const data = region.mapped + offset;
		std::memcpy(data, a_bytes.data(), a_bytes.size());
		std::memset(data + a_bytes.size(), 0, size - a_bytes.size());
		return { region.srvIndex, static_cast<std::uint32_t>(region.offset) + offset, size, region.ConstantView(offset) };
	}

	void EndFrame()
	{
		if (!FrameAnchors::IsRenderOwner())
			return;
		// Every execution of the frame has been submitted, so the arena takes the regions back once the GPU is done with the work issued by now.
		auto& uploads = Uploads();
		uploads.regions.clear();
		uploads.used = 0;
	}
}
