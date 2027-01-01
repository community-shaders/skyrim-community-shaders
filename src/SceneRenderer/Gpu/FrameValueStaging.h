#pragma once

// The mapped buffer the frame values' uploads are staged in. It is a buffer of the scene set, sized by the row buffers the set names, so a
// frame adopts both together.

#include "RenderGraph/FrameClock.h"

#include <ORGModuleServices/GrowableBufferTypes.h>

#include <cstddef>
#include <cstdint>
#include <memory>

namespace org
{
	class Buffer;
}

namespace SceneRenderer
{
	/**
	 * @brief One version of the staging buffer and its mapping: a slice per frame slot. The snapshot builder makes it. The uploads and runs that
	 * use it hold it, and the last of them ends the mapping. Its memory is write-combined, so it is never read here.
	 */
	class FrameValueStaging
	{
	public:
		static constexpr std::uint32_t kSlices = ::RenderGraph::FrameClock::kSlots;
		/** @brief A unit is this many bytes of every slice. */
		static constexpr std::uint64_t kUnitBytes = 256;
		static constexpr org::services::BufferExtent kExtent{ 0, kUnitBytes * kSlices, 4 };

		/** @brief The buffer's first version, in video memory the CPU can write where the device has enough of it, else in host memory. */
		static std::shared_ptr<org::Buffer> MakeFirst(std::uint64_t a_units, const char* a_name);

		/** @brief Maps the version a sealed set names. Fatal when it can't. */
		explicit FrameValueStaging(const org::services::NamedEntry& a_entry);
		~FrameValueStaging();
		FrameValueStaging(const FrameValueStaging&) = delete;
		FrameValueStaging& operator=(const FrameValueStaging&) = delete;

		std::uint64_t Serial() const { return serial; }
		std::uint32_t SrvIndex() const { return srvIndex; }
		std::uint64_t SliceBytes() const { return sliceBytes; }
		/** @brief The slice's first byte in the buffer. */
		std::uint32_t Offset(std::uint32_t a_slice) const { return static_cast<std::uint32_t>(a_slice * sliceBytes); }
		std::byte* Slice(std::uint32_t a_slice) const { return mapped + a_slice * sliceBytes; }

	private:
		std::shared_ptr<const org::BufferVersion> version;
		std::byte* mapped = nullptr;
		std::uint64_t serial = 0, sliceBytes = 0;
		std::uint32_t srvIndex = 0;
	};
}
