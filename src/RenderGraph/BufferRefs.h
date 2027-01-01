#pragma once

// Buffer view refs. BasicRHI makes a buffer's raw view pair on first use and frees it with the buffer.

#include "RenderGraph/BufferRef.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/UndeclaredAccess.h"

#include <rhi.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace org
{
	class Buffer;
	class VersionedBuffer;
	class RenderPassBuilder;
	struct FramePreparationContext;
	struct ResourceBindingToken;
}

namespace RenderGraph
{
	inline BufferRef ToBufferRef(rhi::BufferViewRef a_ref) { return { a_ref.viewSlot, a_ref.byteOffset }; }

	/** @brief BufferRefOf without the undeclared-access note. Any thread. */
	inline BufferRef MakeBufferRef(rhi::Device a_device, rhi::ResourceHandle a_buffer, std::uint64_t a_offset, std::source_location)
	{
		return a_device ? ToBufferRef(a_device.GetBufferViewRef({ a_buffer, a_offset })) : BufferRef{};
	}

	/** @brief A raw ref by handle, which the undeclared-access check raises at a_where. Any thread. */
	inline BufferRef BufferRefOf(rhi::Device a_device, rhi::ResourceHandle a_buffer, std::uint64_t a_offset = 0,
		std::source_location a_where = std::source_location::current())
	{
		if (UndeclaredAccess::On())
			UndeclaredAccess::NoteRhiBuffer(a_buffer.index, a_buffer.generation, a_where);
		return MakeBufferRef(a_device, a_buffer, a_offset, a_where);
	}

	/** @brief The same on the graph host's device; null without a host. */
	BufferRef BufferRefOf(const org::Buffer& a_buffer, std::uint64_t a_offset = 0, std::source_location a_where = std::source_location::current());

	/** @brief For a buffer that every reading pass declares, so the undeclared-access check skips it. Name those passes at the call. */
	BufferRef DeclaredRefOf(const org::Buffer& a_buffer, std::uint64_t a_offset = 0, std::source_location a_where = std::source_location::current());
	/** @brief For a buffer made before the graph host is reachable. */
	BufferRef DeclaredRefOf(rhi::Device a_device, const org::Buffer& a_buffer, std::uint64_t a_offset = 0,
		std::source_location a_where = std::source_location::current());

	/** @brief The frame for latch checks. Never 0. */
	inline std::uint64_t RefFrame() { return FrameClock::PresentSerial(); }

	/** @brief The ref a site last latched for a buffer at commit, and the few before it. Set it to the ref at byte 0. Any thread. */
	class RefLatch
	{
	public:
		/** @brief Enough for the frames in flight that a preparation may be for. */
		static constexpr std::size_t kHistory = 4;

		/** @brief The latest ref with its frame, and those before it, newest first. */
		struct Snapshot
		{
			BufferRef ref;
			std::uint64_t frame = 0;
			std::array<BufferRef, kHistory> history{};
		};

		void Set(BufferRef a_ref) noexcept
		{
			const auto frame = RefFrame();
			std::lock_guard guard(lock);
			if (latest.ref.Bits() != a_ref.Bits()) {
				for (std::size_t i = kHistory - 1; i > 0; --i)
					latest.history[i] = latest.history[i - 1];
				latest.history[0] = latest.ref;
			}
			latest.ref = a_ref;
			latest.frame = frame;
		}
		BufferRef Get() const noexcept
		{
			std::lock_guard guard(lock);
			return latest.ref;
		}
		Snapshot Take() const noexcept
		{
			std::lock_guard guard(lock);
			return latest;
		}

	private:
		mutable std::mutex lock;
		Snapshot latest;
	};

	/** @brief A pass's buffers whose refs are latched at commit. Cheap to copy. */
	struct DeclaredRefs
	{
		struct Entry;
		std::shared_ptr<std::vector<Entry>> entries;
	};

	/** @brief Read declares a shader resource, Write an unordered access. */
	enum class RefAccess
	{
		Read,
		Write
	};

	/** @brief Graph build. Declares a_buffer without views, since a ref is BasicRHI's own view pair. */
	org::ResourceBindingToken DeclareRef(org::RenderPassBuilder& a_builder, const std::shared_ptr<org::Buffer>& a_buffer, RefAccess a_access, std::string_view a_what,
		std::shared_ptr<const RefLatch> a_latch, DeclaredRefs& a_out);
	/** @brief The check uses the version bound to the preparation. Not for a late-bound buffer. */
	org::ResourceBindingToken DeclareRef(org::RenderPassBuilder& a_builder, org::VersionedBuffer& a_buffer, RefAccess a_access, std::string_view a_what,
		std::shared_ptr<const RefLatch> a_latch, DeclaredRefs& a_out);
	/** @brief For a late-bound buffer, whose declaration resolves to a stand-in: the check uses the version published at Prepare. */
	org::ResourceBindingToken DeclareLateRef(org::RenderPassBuilder& a_builder, const std::shared_ptr<org::VersionedBuffer>& a_buffer, RefAccess a_access,
		std::string_view a_what, std::shared_ptr<const RefLatch> a_latch, DeclaredRefs& a_out);

	/** @brief A per-frame buffer outside the graph, declared as a late-bound VersionedBuffer, so publishing needs no graph build. */
	class LateRefBuffer
	{
	public:
		/** @brief Any thread. */
		explicit LateRefBuffer(std::string_view a_name);
		/** @brief Render thread. Makes a_backing current and latches a_used, or a_backing's own ref. Null clears the latch. Returns the ref at byte 0. */
		BufferRef Publish(const std::shared_ptr<org::Buffer>& a_backing, std::shared_ptr<const void> a_owner, BufferRef a_used = {});
		/** @brief Graph build. */
		void Declare(org::RenderPassBuilder& a_builder, RefAccess a_access, DeclaredRefs& a_out) const;

	private:
		std::string name;
		std::shared_ptr<org::VersionedBuffer> buffer;
		std::shared_ptr<RefLatch> latch = std::make_shared<RefLatch>();
	};

	/** @brief Prepare, on the host's thread. Checks each latched ref against the declared buffer's backing, and logs mismatches. */
	void CheckDeclaredRefs(const DeclaredRefs& a_refs, const org::FramePreparationContext& a_preparation, std::string_view a_site);
}
