// D3D12's descriptor tables of the frame record's textures.
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Render/Internal.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/Runtime/EventQueue.h>
#include <Render/Runtime/IDescriptorService.h>

namespace SceneRenderer::Draws
{
	namespace
	{
		std::vector<rhi::DescriptorSlot> AllocateTables(org::runtime::IDescriptorService& a_service, std::uint32_t a_tables)
		{
			auto slots = a_service.AllocateDescriptorSlotRange(rhi::DescriptorHeapType::CbvSrvUav, true, a_tables * kTextureRegisters);
			if (slots.size() != std::size_t(a_tables) * kTextureRegisters)
				::RenderGraph::Fatal("DCLF frame textures", fmt::format("the descriptor service gave no range of {} slots", a_tables * kTextureRegisters));
			return slots;
		}
		void RetireSlots(org::runtime::IDescriptorService& a_service, std::span<const rhi::DescriptorSlot> a_slots)
		{
			for (const auto& slot : a_slots)
				a_service.RetireDescriptorSlot(slot);
		}
	}

	/** @brief A table's last holder, on any thread, queues it here after the GPU's last use. Only the render thread takes tables. */
	struct FrameTextureTables::Pool
	{
		// More than the frames in flight hold, one per written record.
		static constexpr std::uint32_t kGrow = 32;

		explicit Pool(std::shared_ptr<org::runtime::IDescriptorService> a_service) :
			service(std::move(a_service)) { Grow(); }
		~Pool()
		{
			RetireSlots(*service, slots);
		}

		void Grow()
		{
			const auto made = AllocateTables(*service, kGrow);
			for (std::uint32_t t = 0; t < kGrow; ++t)
				free.push_back(made[std::size_t(t) * kTextureRegisters]);
			slots.insert(slots.end(), made.begin(), made.end());
		}
		/** @brief Render thread. The first slot of a table. */
		rhi::DescriptorSlot Take()
		{
			if (free.empty())
				returned.Drain([this](rhi::DescriptorSlot&& a_table) { free.push_back(a_table); });
			if (free.empty()) {
				Grow();
				logger::info("[DCLF] frame texture tables: {} held tables", slots.size() / kTextureRegisters);
			}
			const auto table = free.back();
			free.pop_back();
			return table;
		}

		std::shared_ptr<org::runtime::IDescriptorService> service;
		org::runtime::EventQueue<rhi::DescriptorSlot, 64> returned;
		std::vector<rhi::DescriptorSlot> free;   // each table's first slot
		std::vector<rhi::DescriptorSlot> slots;  // to retire
	};

	std::shared_ptr<FrameTextureTables> FrameTextureTables::Create(rhi::Device a_device)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		auto service = host && org::host::Graph(*host) ? org::host::Graph(*host)->RetainDescriptorService() : nullptr;
		if (!service) {
			logger::error("[DCLF] frame texture tables: no descriptor service");
			return nullptr;
		}
		return std::make_shared<FrameTextureTables>(a_device, std::move(service));
	}

	FrameTextureTables::FrameTextureTables(rhi::Device a_device, std::shared_ptr<org::runtime::IDescriptorService> a_service) :
		device(a_device), service(std::move(a_service)), pool(std::make_shared<Pool>(service))
	{
		heap = pool->slots.front().heap;
		for (auto& range : ranges)
			range.store(kNoRange, std::memory_order_relaxed);
		(void)MakeRange(0);
	}

	FrameTextureTables::~FrameTextureTables()
	{
		for (const auto& range : ranges)
			if (const std::uint32_t first = range.load(std::memory_order_acquire); first != kNoRange)
				for (std::uint32_t s = 0; s < kRangeLeases * kTextureRegisters; ++s)
					service->RetireDescriptorSlot(rhi::DescriptorSlot(heap, first + s));
	}

	std::uint32_t FrameTextureTables::MakeRange(std::uint32_t a_range)
	{
		const auto made = AllocateTables(*service, kRangeLeases);
		std::uint32_t first = kNoRange;
		if (ranges[a_range].compare_exchange_strong(first, made.front().index, std::memory_order_acq_rel, std::memory_order_acquire)) {
			if (a_range)
				logger::info("[DCLF] frame texture tables: made those of run leases {} to {}", a_range * kRangeLeases, (a_range + 1) * kRangeLeases - 1);
			return made.front().index;
		}
		RetireSlots(*service, made);
		return first;
	}

	rhi::DescriptorSlot FrameTextureTables::TableOf(const org::RunRef& a_run)
	{
		const std::uint32_t range = a_run.lease / kRangeLeases;
		if (range >= kRanges)
			::RenderGraph::Fatal("DCLF frame textures", fmt::format("run lease {} is past the {} that have tables", a_run.lease, kRanges * kRangeLeases));
		std::uint32_t first = ranges[range].load(std::memory_order_acquire);
		if (first == kNoRange) [[unlikely]]
			first = MakeRange(range);
		return rhi::DescriptorSlot(heap, first + (a_run.lease % kRangeLeases) * kTextureRegisters);
	}

	std::uint32_t FrameTextureTables::First(const org::RunRef& a_run)
	{
		return TableOf(a_run).index;
	}

	void FrameTextureTables::Copy(const rhi::DescriptorSlot& a_first)
	{
		if (const auto result = device.CopyShaderResourceViews(a_first, { current.data(), kTextureRegisters }); result != rhi::Result::Ok) {
			std::string indices;
			for (std::uint32_t t = 0; t < kTextureRegisters; ++t)
				indices += fmt::format(" t{}={}", t, current[t]);
			::RenderGraph::Fatal("DCLF frame textures", fmt::format("the frame record's views could not be copied ({}):{}", static_cast<int>(result), indices));
		}
	}

	void FrameTextureTables::Write(const org::RunRef& a_run, std::span<const std::uint32_t, kTextureRegisters> a_textures)
	{
		std::ranges::copy(a_textures, current.begin());
		written = true;
		held.reset();
		// Every slot, since a view can be made again in the same slot, so an equal index may name another texture.
		Copy(TableOf(a_run));
	}

	void FrameTextureTables::Carry(const org::RunRef& a_run)
	{
		// Before the first record nothing draws.
		if (written)
			Copy(TableOf(a_run));
	}

	std::shared_ptr<const FrameTextureTables::Held> FrameTextureTables::Hold()
	{
		if (held)
			return held;
		if (!written)
			::RenderGraph::Fatal("DCLF frame textures", "a table was asked for before the first frame record");
		struct Table final : Held
		{
			rhi::DescriptorSlot slot;
			std::shared_ptr<Pool> pool;
			~Table() override { pool->returned.Push(slot); }
		};
		auto table = std::make_shared<Table>();
		table->pool = pool;
		table->slot = pool->Take();
		table->first = table->slot.index;
		Copy(table->slot);
		held = std::move(table);
		return held;
	}
}
