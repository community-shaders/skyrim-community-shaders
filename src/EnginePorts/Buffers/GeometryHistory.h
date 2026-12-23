#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace org
{
	class RangeItem;
}

namespace RenderGraph::Engine::Buffers
{
	/**
	 * @brief The last Capacity events of one writer. A new event replaces the oldest, so the memory is fixed.
	 * One thread writes. Read, on any thread, leaves out events the writer may be replacing meanwhile.
	 */
	template <class T, std::size_t Capacity>
	class EventRing
	{
		static_assert((Capacity & (Capacity - 1)) == 0);

	public:
		void Push(const T& a_event)
		{
			const auto at = written.load(std::memory_order_relaxed);
			(*events)[at & (Capacity - 1)] = a_event;
			written.store(at + 1, std::memory_order_release);
		}

		/** @brief The events, oldest first. a_lost: how many were replaced since the start. */
		std::vector<T> Read(std::uint64_t& a_lost) const
		{
			const auto end = written.load(std::memory_order_acquire);
			std::uint64_t first = end > Capacity ? end - Capacity : 0;
			std::vector<T> read;
			read.reserve(static_cast<std::size_t>(end - first));
			for (auto i = first; i < end; ++i)
				read.push_back((*events)[i & (Capacity - 1)]);
			const auto now = written.load(std::memory_order_acquire) + 1;
			const auto safe = now > Capacity ? now - Capacity : 0;
			if (safe > first) {
				read.erase(read.begin(), read.begin() + static_cast<std::ptrdiff_t>(std::min<std::uint64_t>(safe - first, read.size())));
				first = safe;
			}
			a_lost = first;
			return read;
		}
		static constexpr std::size_t Bytes() { return Capacity * sizeof(T); }

	private:
		std::unique_ptr<std::array<T, Capacity>> events = std::make_unique<std::array<T, Capacity>>();
		std::atomic<std::uint64_t> written{ 0 };
	};

	/**
	 * @brief What happened to the static vertex and index buffers in the geometry pool: the checksum of the bytes they were made with,
	 * when they were made, and where the pool moved them. A capture checks the GPU's bytes against it.
	 */
	namespace GeometryHistory
	{
		/** @brief One place in the pool, as shaders address it. */
		struct Place
		{
			std::uint32_t view = 0, offset = 0;
		};
		struct Move
		{
			std::uint64_t contents = 0;  // RangeItem::Contents
			std::uint32_t frame = 0, batch = 0;
			Place from, to;
		};
		struct Record
		{
			std::uint64_t checksum = 0;  // Checksum of the bytes the engine gave
			std::weak_ptr<org::RangeItem> item;
			Place made, last;
			std::uint32_t bytes = 0;
			std::uint32_t frame = 0;  // when it was made
			std::uint32_t moves = 0;
			bool rewritten = false;  // a plugin has written into it since, so the checksum no longer describes it
			std::uintptr_t maker = 0;  // the code that asked for it: the caller of the engine's creator, or of the device
		};

		std::uint64_t Checksum(const void* a_data, std::size_t a_bytes);

		/** @brief Any thread. a_data are the bytes a_item was made with, a_maker an address in the code that asked for it. */
		void Created(const std::shared_ptr<org::RangeItem>& a_item, const void* a_data, std::uintptr_t a_maker);

		/** @brief The presenting thread, once a frame. Files what was created and moved since. */
		void EndFrame();

		/** @brief The presenting thread. */
		std::optional<Record> Find(std::uint64_t a_contents);

		/** @brief The live buffers of one kind (org::RangeItem::Kind), and those of them whose bytes a live one before them has too. */
		struct KindCensus
		{
			std::string kind;
			std::uint64_t buffers = 0, bytes = 0;
			std::uint64_t copies = 0, copyBytes = 0;
		};
		/** @brief The presenting thread. By size, largest first. It goes through every live buffer, so it is for a request, not for each frame. */
		std::vector<KindCensus> Census();

		/** @brief Any thread. The kept moves, oldest first. */
		std::vector<Move> Moves(std::uint64_t& a_lost);

		struct Costs
		{
			std::uint64_t created = 0, createdBytes = 0;
			double checksumMs = 0.0;  // on the loading threads, all together
			std::uint64_t frames = 0;
			double frameMs = 0.0;  // EndFrame, all frames together
			double longestFrameMs = 0.0;
			std::uint64_t records = 0, memoryBytes = 0;
			std::uint64_t movesMissed = 0;  // times the pool's own list no longer reached back far enough
		};
		/** @brief The presenting thread. */
		Costs GetCosts();
	}
}
