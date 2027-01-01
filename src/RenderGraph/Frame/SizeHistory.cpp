#include "RenderGraph/Frame/SizeHistory.h"

#include <algorithm>
#include <atomic>
#include <mutex>

namespace RenderGraph::Frame::SizeHistory
{
	namespace
	{
		struct Sizes
		{
			std::atomic<std::uint64_t> newest{ 0 };
			std::mutex mutex;
			std::vector<Size> all;

			void Note(Size a_size)
			{
				newest.store(static_cast<std::uint64_t>(a_size.width) << 32 | a_size.height, std::memory_order_relaxed);
				const std::lock_guard lock(mutex);
				// A window dragged larger passes through many.
				if (a_size && all.size() < 64 && !std::ranges::contains(all, a_size))
					all.push_back(a_size);
			}

			Size Newest() const
			{
				const auto value = newest.load(std::memory_order_relaxed);
				return { static_cast<std::uint32_t>(value >> 32), static_cast<std::uint32_t>(value) };
			}

			std::vector<Size> All()
			{
				const std::lock_guard lock(mutex);
				return all;
			}
		};

		// Never destroyed: writers may run during process teardown.
		Sizes& OfRender()
		{
			static auto* const sizes = new Sizes;
			return *sizes;
		}
		Sizes& OfDisplay()
		{
			static auto* const sizes = new Sizes;
			return *sizes;
		}
	}

	void NoteRender(Size a_size) { OfRender().Note(a_size); }
	void NoteDisplay(Size a_size) { OfDisplay().Note(a_size); }

	Size Render() { return OfRender().Newest(); }
	Size Display() { return OfDisplay().Newest(); }

	History Take() { return { Render(), Display(), OfRender().All(), OfDisplay().All() }; }
}
