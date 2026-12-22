#pragma once

// Memory for acceleration structures: pages of storage, cut into ranges. Render thread only.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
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
			std::map<std::uint64_t, std::uint64_t> holes;  // offset to size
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

		/** @brief An arena that makes pages with a_make while they fit a_limit. Empty pages go. */
		Arena(std::uint64_t a_pageBytes, std::uint64_t a_limit, std::function<std::shared_ptr<org::Buffer>(std::uint64_t)> a_make) :
			pageBytes(a_pageBytes), limit(a_limit), make(std::move(a_make)) {}
		/** @brief An arena over one buffer that is there already. */
		explicit Arena(std::shared_ptr<org::Buffer> a_buffer) :
			pageBytes(a_buffer->GetSize()), limit(pageBytes) { AddPage(std::move(a_buffer), pageBytes); }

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
			if (!make || wanted > room)
				return {};
			AddPage(make(wanted), wanted);
			return Take(pages.back(), bytes);
		}

		void Free(const Range& a_range)
		{
			if (!a_range)
				return;
			auto& page = *a_range.page;
			page.used -= a_range.bytes;
			std::uint64_t offset = a_range.offset, bytes = a_range.bytes;
			auto next = page.holes.lower_bound(offset);
			if (next != page.holes.begin())
				if (const auto before = std::prev(next); before->first + before->second == offset) {
					offset = before->first;
					bytes += before->second;
					page.holes.erase(before);
				}
			if (next != page.holes.end() && a_range.offset + a_range.bytes == next->first) {
				bytes += next->second;
				page.holes.erase(next);
			}
			page.holes.emplace(offset, bytes);
			if (!page.used && make)
				std::erase(pages, a_range.page);
		}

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
		Range Take(const std::shared_ptr<Page>& a_page, std::uint64_t a_bytes)
		{
			for (auto hole = a_page->holes.begin(); hole != a_page->holes.end(); ++hole) {
				if (hole->second < a_bytes)
					continue;
				const auto [offset, size] = *hole;
				a_page->holes.erase(hole);
				if (size > a_bytes)
					a_page->holes.emplace(offset + a_bytes, size - a_bytes);
				a_page->used += a_bytes;
				return { a_page, offset, a_bytes, this };
			}
			return {};
		}

		void AddPage(std::shared_ptr<org::Buffer> a_buffer, std::uint64_t a_bytes)
		{
			auto page = std::make_shared<Page>();
			page->buffer = std::move(a_buffer);
			page->bytes = a_bytes;
			page->holes.emplace(0, a_bytes);
			pages.push_back(std::move(page));
		}

		std::vector<std::shared_ptr<Page>> pages;
		std::uint64_t pageBytes = 0, limit = 0;
		std::function<std::shared_ptr<org::Buffer>(std::uint64_t)> make;
	};

	/** @brief A bottom level structure and its place. Its owner frees it once the GPU is done with it. */
	struct Structure
	{
		Arena::Range place;
		rhi::AccelerationStructurePtr structure;
		std::uint64_t address = 0;
	};
	/** @brief Makes the structure at a_out's place. */
	bool MakeStructure(rhi::Device a_device, Structure& a_out, std::uint64_t a_bytes, rhi::RayTracingAccelerationStructureBuildFlags a_flags, const char* a_name);
	/** @brief A buffer of the ray scene's own. a_written: shaders may write it. */
	std::shared_ptr<org::Buffer> MakeBuffer(const char* a_name, std::uint64_t a_bytes, rhi::HeapType a_heap, bool a_written, bool a_structures = false);
	/** @brief What an arena makes its pages with. */
	std::function<std::shared_ptr<org::Buffer>(std::uint64_t)> PagesOf(const char* a_name, bool a_structures);
}
