#pragma once

namespace org
{
	class Buffer;
}

namespace org::services
{
	struct ShrinkPolicy;
	struct BackingPoolHooks;
}

namespace SceneRenderer
{
	namespace PooledBackings
	{
		/**
		 * @brief 0 without a graph host. Marks the buffer FollowAtIdle: the caller reads the address again when buffers moved (SceneBufferSet).
		 */
		std::uint64_t DeviceAddressOf(const org::Buffer& a_buffer);

		/**
		 * @brief For long-lived backings: allocated off the render thread, retired on the cleanup lane. One asked with its device address is
		 * marked FollowAtIdle and reports address 0, since a move would leave it stale. Use DeviceAddressOf.
		 */
		org::services::BackingPoolHooks Hooks();

		/** @brief For backings made about once a frame or scene revision: in ORG's PerFrame memory group, which never moves, so address holds. */
		org::services::BackingPoolHooks PerFrameHooks();

		/** @brief The spareFree of pools that publish about once a frame. */
		std::uint32_t PerFrameSpares();

		/** @brief The shrink policy of every growable scene buffer (TableSizes::kShrinkAtPercent). */
		const org::services::ShrinkPolicy& Shrink();

		/**
		 * @brief Any thread. Whether a table's new version of a_bytes fits in video memory beside everything in use, the old version too. For
		 * changes of size that can wait. What must grow goes to the memory gate.
		 */
		bool RoomFor(std::uint64_t a_bytes);
	}
}
