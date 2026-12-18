#pragma once

#include "RenderGraph/BufferRef.h"

// The index pool's ranges, one per geometry slot, and what an update copies into them. No GPU objects.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <vector>

namespace SceneRenderer::Draws
{
	/** @brief A quarter of slack over the held indices, to absorb fragmentation before a relayout. */
	constexpr std::uint64_t PoolSlack(std::uint64_t a_indices)
	{
		return a_indices + a_indices / 4;
	}

	struct IndexRanges
	{
		static constexpr std::uint32_t kNoRange = ~0u;
		// What a slot's range is copied from. No indices: the slot needs no range.
		struct Source
		{
			std::uint32_t indices = 0;
			std::uint64_t contents = 0;  // GeometryBuffers::indexContents
			std::uint64_t bytes = 0;
			RenderGraph::BufferRef ref;
		};
		// A slot's range. The count is even to keep 4-byte alignment.
		struct Range
		{
			std::uint32_t first = kNoRange, count = 0;
			std::uint64_t contents = 0;  // what the indices were copied from
			std::uint64_t bytes = 0;
			RenderGraph::BufferRef ref;
		};
		// The versions an update fills, in elements.
		struct Room
		{
			std::uint64_t indices = 0, firsts = 0, copies = 0;
			bool filled = false;  // the indices version already holds every range
		};
		// What an update did with a slot's range, for the capture's mesh history.
		struct Note
		{
			enum class What : std::uint8_t
			{
				Given,
				Released,
				Waiting
			};
			What what = What::Given;
			std::uint32_t slot = 0, first = kNoRange, count = 0;
			std::uint64_t contents = 0;
		};
		struct Update
		{
			std::vector<Note> notes;
			bool relaidOut = false;                            // every held range was packed into a new place and copied again
			std::vector<std::array<std::uint32_t, 4>> copies;  // a ref's two words, the first index, the words to copy
			std::vector<std::uint32_t> changed;                // sorted, the slots whose first index may have changed
			bool allFirsts = false;
			bool firstsMoved = false;  // a slot's first index or contents changed, or the slot count did
			bool fragmented = false;   // a range found no place though there is room enough
		};

		std::vector<Range> slots;
		std::vector<std::uint32_t> slotFirst;         // per geometry slot, kNoRange without a range
		std::vector<std::uint32_t> waiting;           // slots waiting for growth, retried by every update
		std::map<std::uint32_t, std::uint32_t> free;  // first -> count
		std::uint32_t end = 0;                        // past the last range ever given out
		std::uint64_t indicesHeld = 0;                // live indices

		/** @brief Every slot from empty. a_sourceOf(slot) gives its Source. */
		template <class SourceOf>
		Update Rebuild(std::uint32_t a_count, const Room& a_room, SourceOf&& a_sourceOf)
		{
			Update update;
			free.clear();
			end = 0;
			indicesHeld = 0;
			waiting.clear();
			slots.assign(a_count, {});
			slotFirst.assign(a_count, kNoRange);
			for (std::uint32_t g = 0; g < a_count; ++g)
				Acquire(g, a_sourceOf(g), a_room, update);
			update.allFirsts = true;
			update.firstsMoved = true;
			return update;
		}

		/** @brief The slots a_named names, the new ones and the waiting ones. a_count never shrinks here. */
		template <class SourceOf, class Named>
		Update Follow(std::uint32_t a_count, const Named& a_named, const Room& a_room, SourceOf&& a_sourceOf)
		{
			Update update;
			auto& changed = update.changed;
			const auto first = static_cast<std::uint32_t>(slots.size());
			update.firstsMoved |= first != a_count;
			slots.resize(a_count);
			slotFirst.resize(a_count, kNoRange);
			for (std::uint32_t g = first; g < a_count; ++g)
				changed.push_back(g);
			for (const std::uint32_t g : a_named)
				if (g < first)
					changed.push_back(g);
			for (const std::uint32_t g : waiting)
				if (g < a_count)
					changed.push_back(g);
			waiting.clear();
			std::sort(changed.begin(), changed.end());
			changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
			// A slot whose buffer moved, or whose record changed otherwise, keeps its range. Its new source must be known before a
			// relayout, which copies every range again and may not read memory the tables no longer lease.
			std::erase_if(changed, [&](std::uint32_t g) {
				auto& range = slots[g];
				const Source source = a_sourceOf(g);
				if (range.first == kNoRange || !source.indices || source.contents != range.contents || source.indices != range.count)
					return false;
				range.ref = source.ref;
				range.bytes = source.bytes;
				return true;
			});
			// Release all before acquiring any. A version not filled yet is laid out again in between.
			for (const std::uint32_t g : changed)
				Release(g, update);
			if (!a_room.filled)
				Relayout(update);
			for (const std::uint32_t g : changed)
				Acquire(g, a_sourceOf(g), a_room, update);
			return update;
		}

	private:
		void Release(std::uint32_t a_slot, Update& a_update)
		{
			auto& range = slots[a_slot];
			a_update.firstsMoved |= slotFirst[a_slot] != kNoRange;
			slotFirst[a_slot] = kNoRange;
			if (range.first == kNoRange) {
				range = {};
				return;
			}
			a_update.notes.push_back({ Note::What::Released, a_slot, range.first, range.count, range.contents });
			// Safe to free at once. The graph orders this frame's copies after every earlier read of the pool.
			auto [at, inserted] = free.emplace(range.first, range.count);
			if (auto next = std::next(at); next != free.end() && at->first + at->second == next->first) {
				at->second += next->second;
				free.erase(next);
			}
			if (at != free.begin()) {
				if (auto previous = std::prev(at); previous->first + previous->second == at->first) {
					previous->second += at->second;
					free.erase(at);
				}
			}
			indicesHeld -= range.count;
			range = {};
		}

		std::uint32_t Allocate(std::uint32_t a_count, std::uint64_t a_capacity)
		{
			for (auto it = free.begin(); it != free.end(); ++it) {
				if (it->second < a_count)
					continue;
				const std::uint32_t first = it->first, rest = it->second - a_count;
				free.erase(it);
				if (rest)
					free.emplace(first + a_count, rest);
				return first;
			}
			if (std::uint64_t(end) + a_count > a_capacity)
				return kNoRange;
			const std::uint32_t first = end;
			end += a_count;
			return first;
		}

		static void CopyOf(const Range& a_range, Update& a_update)
		{
			a_update.copies.push_back({ a_range.ref.viewSlot, a_range.ref.byteOffset, a_range.first, static_cast<std::uint32_t>((a_range.bytes + 3) / 4) });
		}

		// Packs every range into a new version, which frames in flight do not read. Only between the releases and the acquires, so
		// every held range matches the tables.
		void Relayout(Update& a_update)
		{
			free.clear();
			end = 0;
			a_update.copies.clear();
			for (auto& range : slots) {
				if (range.first == kNoRange)
					continue;
				range.first = end;
				end += range.count;
				CopyOf(range, a_update);
			}
			for (std::size_t g = 0; g < slots.size(); ++g)
				slotFirst[g] = slots[g].first;
			a_update.allFirsts = true;
			a_update.firstsMoved = true;
			a_update.relaidOut = true;
		}

		// Ranges are never shared by buffer address. The device reuses a freed buffer's address during a cell load, while the
		// unloaded cell's slots may still hold it.
		void Acquire(std::uint32_t a_slot, const Source& a_source, const Room& a_room, Update& a_update)
		{
			if (!a_source.indices)
				return;
			if (a_slot >= a_room.firsts || a_update.copies.size() >= a_room.copies) {
				waiting.push_back(a_slot);
				a_update.notes.push_back({ Note::What::Waiting, a_slot, kNoRange, a_source.indices, a_source.contents });
				return;
			}
			const std::uint32_t first = Allocate(a_source.indices, a_room.indices);
			if (first == kNoRange) {
				a_update.fragmented |= PoolSlack(indicesHeld + a_source.indices) <= a_room.indices;
				waiting.push_back(a_slot);
				a_update.notes.push_back({ Note::What::Waiting, a_slot, kNoRange, a_source.indices, a_source.contents });
				return;
			}
			auto& range = slots[a_slot];
			range = { first, a_source.indices, a_source.contents, a_source.bytes, a_source.ref };
			slotFirst[a_slot] = first;
			a_update.firstsMoved = true;
			indicesHeld += a_source.indices;
			a_update.notes.push_back({ Note::What::Given, a_slot, first, a_source.indices, a_source.contents });
			CopyOf(range, a_update);
		}
	};
}
