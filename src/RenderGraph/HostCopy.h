#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace org
{
	class Buffer;
}

/**
 * @brief Parts of GPU buffers copied to host memory, for diagnostics that read them back. Nothing waits: the render thread submits the
 * copy behind the frame's work and asks each Present whether the GPU is done with it.
 */
namespace RenderGraph
{
	class HostCopy
	{
	public:
		struct Part
		{
			std::shared_ptr<org::Buffer> from;
			std::uint64_t offset = 0, bytes = 0;
		};

		/** @brief Null when copies can be submitted, else why not. Guest mode cannot: the copies go through native mode's client. Any thread. */
		static const char* Unavailable();

		/**
		 * @brief Render thread. Submits a copy of a_parts, in their order on the graphics queue after everything the frame submitted. a_keep
		 * lives until the GPU is done, beside the buffers. Throws when Unavailable, when a part runs past its buffer or a resource cannot be made.
		 */
		static std::shared_ptr<HostCopy> Submit(std::string_view a_label, std::vector<Part> a_parts, std::shared_ptr<const void> a_keep = {});

		/** @brief Render thread. The other direction, for tests: a_bytes into a_to at a_offset. Done says when it is written. */
		static std::shared_ptr<HostCopy> Write(std::string_view a_label, std::shared_ptr<org::Buffer> a_to, std::uint64_t a_offset, std::span<const std::byte> a_bytes);

		/** @brief Whether the GPU is done. Any thread. */
		bool Done() const;

		/** @brief Once Done, on one thread at a time: part a_part's bytes. They live as long as this. */
		std::span<const std::byte> Bytes(std::size_t a_part) const;
		std::uint64_t Size() const { return size; }

		HostCopy(const HostCopy&) = delete;
		HostCopy& operator=(const HostCopy&) = delete;
		~HostCopy();

	private:
		HostCopy() = default;
		struct Gpu;
		void Make(std::uint64_t a_bytes, bool a_upload);
		std::byte* Map() const;

		std::unique_ptr<Gpu> gpu;
		std::vector<std::uint64_t> offsets, sizes;
		mutable std::byte* mapped = nullptr;
		std::uint64_t size = 0;
	};
}
