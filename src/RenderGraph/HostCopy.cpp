// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/HostCopy.h"

#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Resources/Buffers/Buffer.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace RenderGraph
{
	struct HostCopy::Gpu
	{
		std::shared_ptr<org::Buffer> host;
		rhi::TimelinePtr done;
	};

	HostCopy::~HostCopy()
	{
		if (mapped)
			gpu->host->GetAPIResource().Unmap(0, 0);
	}

	const char* HostCopy::Unavailable()
	{
		return ExternalWork::Available() ? nullptr : "GPU buffers are read back only in native mode";
	}

	void HostCopy::Make(std::uint64_t a_bytes, bool a_upload)
	{
		if (const char* why = Unavailable())
			throw std::runtime_error(why);
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			throw std::runtime_error("the render graph is gone");
		gpu = std::make_unique<Gpu>();
		if (rhi::Failed(org::host::Device(*host).CreateTimeline(gpu->done, 0, "cs.host-copy")))
			throw std::runtime_error("no timeline for the copy");
		gpu->host = org::Buffer::CreateShared(rhi::ContentLifetime::Transient, a_upload ? rhi::HeapType::Upload : rhi::HeapType::Readback, a_bytes);
		gpu->host->SetName(a_upload ? "cs.host-copy.upload" : "cs.host-copy.readback");
		size = a_bytes;
	}

	std::byte* HostCopy::Map() const
	{
		if (!mapped) {
			void* data = nullptr;
			gpu->host->GetAPIResource().Map(&data);
			if (!data)
				throw std::runtime_error("the host's memory could not be mapped");
			mapped = static_cast<std::byte*>(data);
		}
		return mapped;
	}

	std::shared_ptr<HostCopy> HostCopy::Submit(std::string_view a_label, std::vector<Part> a_parts, std::shared_ptr<const void> a_keep)
	{
		std::shared_ptr<HostCopy> copy(new HostCopy());
		std::uint64_t bytes = 0;
		for (const auto& part : a_parts) {
			if (!part.from || part.offset + part.bytes > part.from->GetSize())
				throw std::runtime_error("a part of the copy runs past its buffer");
			copy->offsets.push_back(bytes);
			copy->sizes.push_back(part.bytes);
			bytes += (part.bytes + 63) & ~std::uint64_t(63);
		}
		copy->Make(std::max<std::uint64_t>(bytes, 64), false);
		const rhi::TimelinePoint point{ copy->gpu->done->GetHandle(), 1 };
		struct Held
		{
			std::vector<Part> parts;
			std::shared_ptr<const void> keep;
			std::shared_ptr<HostCopy> copy;
		};
		auto held = std::make_shared<Held>(Held{ std::move(a_parts), std::move(a_keep), copy });
		// The client's submission starts with a full barrier. This one lets the host read what the copies wrote.
		const bool submitted = ExternalWork::SubmitInOrder(
			a_label, {},
			[held](rhi::CommandList& a_list) {
				const auto to = held->copy->gpu->host->GetAPIResource().GetHandle();
				for (std::size_t i = 0; i < held->parts.size(); ++i)
					if (const auto& part = held->parts[i]; part.bytes)
						a_list.CopyBufferRegion(to, held->copy->offsets[i], part.from->GetAPIResource().GetHandle(), part.offset, part.bytes);
				const auto full = rhi::FullMemoryBarrier();
				a_list.Barriers({ .globals = { &full, 1u } });
			},
			held, { &point, 1 });
		if (!submitted)
			throw std::runtime_error("the game is closing");
		return copy;
	}

	std::shared_ptr<HostCopy> HostCopy::Write(std::string_view a_label, std::shared_ptr<org::Buffer> a_to, std::uint64_t a_offset, std::span<const std::byte> a_bytes)
	{
		std::shared_ptr<HostCopy> copy(new HostCopy());
		if (!a_to || a_offset + a_bytes.size() > a_to->GetSize())
			throw std::runtime_error("the write runs past its buffer");
		copy->Make(a_bytes.size(), true);
		std::memcpy(copy->Map(), a_bytes.data(), a_bytes.size());
		const rhi::TimelinePoint point{ copy->gpu->done->GetHandle(), 1 };
		struct Held
		{
			std::shared_ptr<org::Buffer> to;
			std::shared_ptr<HostCopy> copy;
		};
		auto held = std::make_shared<Held>(Held{ std::move(a_to), copy });
		const bool submitted = ExternalWork::SubmitInOrder(
			a_label, {},
			[held, a_offset](rhi::CommandList& a_list) {
				a_list.CopyBufferRegion(held->to->GetAPIResource().GetHandle(), a_offset, held->copy->gpu->host->GetAPIResource().GetHandle(), 0, held->copy->size);
				const auto full = rhi::FullMemoryBarrier();
				a_list.Barriers({ .globals = { &full, 1u } });
			},
			held, { &point, 1 });
		if (!submitted)
			throw std::runtime_error("the game is closing");
		return copy;
	}

	bool HostCopy::Done() const { return gpu->done->GetCompletedValue() >= 1; }

	std::span<const std::byte> HostCopy::Bytes(std::size_t a_part) const { return { Map() + offsets.at(a_part), static_cast<std::size_t>(sizes.at(a_part)) }; }
}
