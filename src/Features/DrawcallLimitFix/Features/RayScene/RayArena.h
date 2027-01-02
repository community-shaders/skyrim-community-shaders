#pragma once

// Memory for acceleration structures: pages of storage, cut into ranges. Render thread only.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <ORGModuleServices/Buffers/RangeAllocator.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace DCLF::Features::RayScene
{
	class Arena
	{
	public:
		struct Page
		{
			std::shared_ptr<org::Buffer> buffer;
			org::buffers::FreeRuns holes;  // in units of kAlignment, like top
			std::uint32_t top = 0;
			std::uint64_t bytes = 0, used = 0;
		};
		struct Range
		{
			std::shared_ptr<Page> page;
			std::uint64_t offset = 0, bytes = 0;
			Arena* arena = nullptr;
			explicit operator bool() const { return page != nullptr; }
		};

		// Both APIs want a structure at a multiple of 256.
		static constexpr std::uint64_t kAlignment = 256;

		/** @brief Makes pages with a_make while they fit a_limit. Empty pages go, but for a_kept. */
		Arena(std::uint64_t a_pageBytes, std::uint64_t a_limit, std::function<std::shared_ptr<org::Buffer>(std::uint64_t)> a_make, std::size_t a_kept = 0) :
			pageBytes(a_pageBytes), limit(a_limit), kept(a_kept), make(std::move(a_make)) {}

		/** @brief What new pages have to fit. Pages that are there stay. */
		void SetLimit(std::uint64_t a_limit) { limit = a_limit; }

		/** @brief Empty when neither a hole nor a new page has the room. */
		Range Allocate(std::uint64_t a_bytes)
		{
			const std::uint64_t bytes = (a_bytes + kAlignment - 1) & ~(kAlignment - 1);
			for (const auto& page : pages)
				if (auto range = Take(page, bytes))
					return range;
			const std::uint64_t room = Bytes() < limit ? limit - Bytes() : 0;
			// A structure larger than a page has a page of its own. The last page may be smaller than the others.
			const std::uint64_t wanted = std::max(bytes, std::min(pageBytes, room));
			if (wanted > room)
				return {};
			AddPage(make(wanted), wanted);
			return Take(pages.back(), bytes);
		}

		void Free(const Range& a_range)
		{
			if (!a_range)
				return;
			auto& page = *a_range.page;
			org::buffers::ReturnRange(page.holes, page.top, UnitsOf(a_range.offset), UnitsOf(a_range.bytes));
			page.used -= a_range.bytes;
			if (!page.used && pages.size() > kept)
				std::erase(pages, a_range.page);
		}

		std::uint64_t PageSize() const { return pageBytes; }
		std::uint64_t Bytes() const
		{
			std::uint64_t bytes = 0;
			for (const auto& page : pages)
				bytes += page->bytes;
			return bytes;
		}
		std::uint64_t Used() const
		{
			std::uint64_t used = 0;
			for (const auto& page : pages)
				used += page->used;
			return used;
		}

	private:
		static std::uint32_t UnitsOf(std::uint64_t a_bytes) { return static_cast<std::uint32_t>(a_bytes / kAlignment); }

		Range Take(const std::shared_ptr<Page>& a_page, std::uint64_t a_bytes)
		{
			const std::uint32_t first = org::buffers::AllocateRange(a_page->holes, a_page->top, UnitsOf(a_bytes), UnitsOf(a_page->bytes));
			if (first == org::buffers::kNoRange)
				return {};
			a_page->used += a_bytes;
			return { a_page, first * kAlignment, a_bytes, this };
		}

		void AddPage(std::shared_ptr<org::Buffer> a_buffer, std::uint64_t a_bytes)
		{
			auto page = std::make_shared<Page>();
			page->buffer = std::move(a_buffer);
			page->bytes = a_bytes;
			pages.push_back(std::move(page));
		}

		std::vector<std::shared_ptr<Page>> pages;
		std::uint64_t pageBytes = 0, limit = 0;
		std::size_t kept = 0;
		std::function<std::shared_ptr<org::Buffer>(std::uint64_t)> make;
	};

	/** @brief The owner frees it once the GPU is done with it. */
	struct Structure
	{
		Arena::Range place;
		rhi::AccelerationStructurePtr structure;
		std::uint64_t address = 0;
	};
	/** @brief What no later run uses. */
	struct Leaving
	{
		std::vector<Structure> structures;
		std::vector<Arena::Range> positions;
	};
	/** @brief Makes the structure at a_out's place. */
	bool MakeStructure(rhi::Device a_device, Structure& a_out, std::uint64_t a_bytes, rhi::RayTracingAccelerationStructureBuildFlags a_flags, const char* a_name);
	/** @brief A buffer of the ray scene's own. a_written: shaders may write it. */
	std::shared_ptr<org::Buffer> MakeBuffer(const char* a_name, std::uint64_t a_bytes, rhi::HeapType a_heap, bool a_written, bool a_structures = false);
	std::function<std::shared_ptr<org::Buffer>(std::uint64_t)> PagesOf(const char* a_name, bool a_structures);
}
