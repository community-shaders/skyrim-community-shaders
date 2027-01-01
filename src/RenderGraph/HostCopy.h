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

namespace FrameAnchors
{
	class Texture;
}

/** @brief Parts of GPU buffers, or a texture, copied to host memory, for diagnostics and screenshots. Nothing waits: the copy goes behind the
*  frame's work submitted so far, and Done is asked each Present. */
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

		/** @brief Why copies can't be submitted, or null. Any thread. */
		static const char* Unavailable();

		/** @brief a_keep lives until the GPU is done. Throws when Unavailable, when a part runs past its buffer or a resource cannot be made.
		*  Render thread. */
		static std::shared_ptr<HostCopy> Submit(std::string_view a_label, std::vector<Part> a_parts, std::shared_ptr<const void> a_keep = {});

		/** @brief The first mip of a graph texture's current version, as part 0. Throws as Submit does, and for a texture without one or in a
		*  block-compressed format. a_depth is a volume's: its slices follow one another, each with the texture's height in rows. Render thread. */
		static std::shared_ptr<HostCopy> SubmitTexture(std::string_view a_label, const FrameAnchors::Texture& a_texture, std::uint32_t a_depth = 1);

		/** @brief Any thread. */
		bool Done() const;

		/** @brief Once Done, on one thread at a time. The bytes live as long as this. */
		std::span<const std::byte> Bytes(std::size_t a_part) const;
		std::uint64_t Size() const { return size; }
		/** @brief Of a texture's rows, in bytes. */
		std::uint32_t RowPitch() const { return rowPitch; }

		HostCopy(const HostCopy&) = delete;
		HostCopy& operator=(const HostCopy&) = delete;
		~HostCopy();

	private:
		HostCopy() = default;
		struct Gpu;
		void Make(std::uint64_t a_bytes);
		std::byte* Map() const;

		std::unique_ptr<Gpu> gpu;
		std::vector<std::uint64_t> offsets, sizes;
		mutable std::byte* mapped = nullptr;
		std::uint64_t size = 0;
		std::uint32_t rowPitch = 0;
	};
}
