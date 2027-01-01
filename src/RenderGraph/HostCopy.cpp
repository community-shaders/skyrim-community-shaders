
#include "RenderGraph/HostCopy.h"

#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/GloballyIndexedResource.h>

#include <algorithm>
#include <stdexcept>

namespace RenderGraph
{
	struct HostCopy::Gpu
	{
		std::shared_ptr<org::Buffer> host;
		rhi::TimelinePtr done;

		/** @brief a_record copies into the buffer it is given. a_keep holds what it reads, and this copy, until the GPU is done. */
		void Submit(std::string_view a_label, std::span<const ExternalWork::Access> a_accesses,
			const std::function<void(rhi::CommandList&, rhi::ResourceHandle)>& a_record, std::shared_ptr<const void> a_keep) const
		{
			const rhi::TimelinePoint point{ done->GetHandle(), 1 };
			// The client's submission starts with a full barrier. This one lets the host read what the copies wrote.
			const bool submitted = ExternalWork::SubmitInOrder(
				a_label, a_accesses,
				[&](rhi::CommandList& a_list) {
					a_record(a_list, host->GetAPIResource().GetHandle());
					const auto full = rhi::FullMemoryBarrier();
					a_list.Barriers({ .globals = { &full, 1u } });
				},
				std::move(a_keep), { &point, 1 });
			if (!submitted)
				throw std::runtime_error("the game is closing");
		}
	};

	HostCopy::~HostCopy()
	{
		if (mapped)
			gpu->host->GetAPIResource().Unmap(0, 0);
	}

	const char* HostCopy::Unavailable()
	{
		return ExternalWork::Available() ? nullptr : "there is no native device to read GPU buffers back with";
	}

	void HostCopy::Make(std::uint64_t a_bytes)
	{
		if (const char* why = Unavailable())
			throw std::runtime_error(why);
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			throw std::runtime_error("the render graph is gone");
		gpu = std::make_unique<Gpu>();
		if (rhi::Failed(org::host::Device(*host).CreateTimeline(gpu->done, 0, "cs.host-copy")))
			throw std::runtime_error("no timeline for the copy");
		gpu->host = org::Buffer::CreateShared(rhi::ContentLifetime::Transient, rhi::HeapType::Readback, a_bytes);
		gpu->host->SetName("cs.host-copy.readback");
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
			if (!part.from || part.offset > part.from->GetSize() || part.bytes > part.from->GetSize() - part.offset)
				throw std::runtime_error("a part of the copy runs past its buffer");
			copy->offsets.push_back(bytes);
			copy->sizes.push_back(part.bytes);
			bytes += (part.bytes + 63) & ~std::uint64_t(63);
		}
		copy->Make(std::max<std::uint64_t>(bytes, 64));
		struct Held
		{
			std::vector<Part> parts;
			std::shared_ptr<const void> keep;
			std::shared_ptr<HostCopy> copy;
		};
		auto held = std::make_shared<Held>(Held{ std::move(a_parts), std::move(a_keep), copy });
		copy->gpu->Submit(
			a_label, {},
			[&](rhi::CommandList& a_list, rhi::ResourceHandle a_to) {
				for (std::size_t i = 0; i < held->parts.size(); ++i)
					if (const auto& part = held->parts[i]; part.bytes)
						a_list.CopyBufferRegion(a_to, copy->offsets[i], part.from->GetAPIResource().GetHandle(), part.offset, part.bytes);
			},
			held);
		return copy;
	}

	std::shared_ptr<HostCopy> HostCopy::SubmitTexture(std::string_view a_label, const FrameAnchors::Texture& a_texture, std::uint32_t a_depth)
	{
		struct Held
		{
			std::shared_ptr<org::GloballyIndexedResource> from;
			std::shared_ptr<HostCopy> copy;
		};
		const auto held = std::make_shared<Held>(Held{ a_texture.Current(), std::shared_ptr<HostCopy>(new HostCopy()) });
		const auto width = a_texture.Width(), height = a_texture.Height();
		const auto texelBytes = rhi::FormatByteSize(a_texture.Format());
		if (!held->from || !held->from->GetAPIResource().GetHandle().valid() || !width || !height || !texelBytes)
			throw std::runtime_error("the texture has no texels to copy");
		auto& copy = *held->copy;
		copy.rowPitch = (width * texelBytes + 255u) & ~255u;
		copy.offsets.push_back(0);
		copy.sizes.push_back(std::uint64_t(copy.rowPitch) * height * a_depth);
		copy.Make(copy.sizes.front());
		const auto access = ExternalWork::Access::CopySource(*held->from);
		copy.gpu->Submit(
			a_label, { &access, 1 },
			[&](rhi::CommandList& a_list, rhi::ResourceHandle a_to) {
				rhi::BufferTextureCopyFootprint region{};
				region.texture = held->from->GetAPIResource().GetHandle();
				region.buffer = a_to;
				region.footprint = { 0, copy.rowPitch, width, height, a_depth };
				a_list.CopyTextureToBuffer(region);
			},
			held);
		return held->copy;
	}

	bool HostCopy::Done() const { return gpu->done->GetCompletedValue() >= 1; }

	std::span<const std::byte> HostCopy::Bytes(std::size_t a_part) const { return { Map() + offsets.at(a_part), static_cast<std::size_t>(sizes.at(a_part)) }; }
}
