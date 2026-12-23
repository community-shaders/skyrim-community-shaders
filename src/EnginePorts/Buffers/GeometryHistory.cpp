#include "EnginePorts/Buffers/GeometryHistory.h"

#include "Globals.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "State.h"

#include <Resources/RangePool.h>

#include <chrono>
#include <map>
#include <set>

#define XXH_INLINE_ALL
#include <xxhash.h>

namespace RenderGraph::Engine::Buffers::GeometryHistory
{
	namespace
	{
		// Records looked at per frame for geometry that is gone.
		constexpr std::size_t kPrunedPerFrame = 64;

		struct New
		{
			std::uint64_t contents = 0;
			Record record;
		};

		struct Ledger
		{
			Frame::EventQueue<New, 4096> created;
			ankerl::unordered_dense::map<std::uint64_t, Record> records;
			EventRing<Move, std::size_t(1) << 16> moves;
			std::uint64_t cursor = 0;
			std::size_t pruned = 0;
			bool started = false;
			Costs costs;
		};
		// Lives as long as the process, like the queue in it.
		Ledger& Get()
		{
			static auto* ledger = new Ledger();
			return *ledger;
		}
		std::atomic<std::uint64_t> checksumNanoseconds{ 0 }, createdBytes{ 0 }, createdCount{ 0 };

		std::uint32_t FrameNow() { return globals::state ? static_cast<std::uint32_t>(globals::state->frameCountAtomic.load(std::memory_order_relaxed)) : 0u; }

		Place PlaceOf(const org::RangeItem& a_item)
		{
			const auto ref = a_item.Current()->Ref();
			return { ref.viewSlot, ref.byteOffset };
		}

		void NoteMove(Ledger& a_ledger, std::uint64_t a_contents, Record& a_record, std::uint32_t a_frame, std::uint64_t a_batch)
		{
			const auto item = a_record.item.lock();
			if (!item)
				return;
			const auto to = PlaceOf(*item);
			if (to.view == a_record.last.view && to.offset == a_record.last.offset)
				return;
			a_ledger.moves.Push({ a_contents, a_frame, static_cast<std::uint32_t>(a_batch), a_record.last, to });
			a_record.last = to;
			++a_record.moves;
		}

		/** @brief One object the pool named: a move is noted, and a written object is filed under its new number. */
		void Follow(Ledger& a_ledger, std::uint64_t a_contents, std::uint32_t a_frame, std::uint64_t a_batch)
		{
			const auto it = a_ledger.records.find(a_contents);
			if (it == a_ledger.records.end())
				return;
			NoteMove(a_ledger, a_contents, it->second, a_frame, a_batch);
			const auto item = it->second.item.lock();
			const std::uint64_t now = item ? item->Contents() : a_contents;
			if (now == a_contents)
				return;
			Record record = std::move(it->second);
			record.rewritten = true;
			a_ledger.records.erase(it);
			a_ledger.records.insert_or_assign(now, std::move(record));
		}
	}

	std::uint64_t Checksum(const void* a_data, std::size_t a_bytes)
	{
		return XXH3_64bits(a_data, a_bytes);
	}

	void Created(const std::shared_ptr<org::RangeItem>& a_item, const void* a_data, std::uintptr_t a_maker)
	{
		if (!a_item || !a_data)
			return;
		const auto start = std::chrono::steady_clock::now();
		New made;
		made.contents = a_item->Contents();
		made.record.checksum = Checksum(a_data, a_item->Bytes());
		checksumNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
		createdBytes.fetch_add(a_item->Bytes(), std::memory_order_relaxed);
		createdCount.fetch_add(1, std::memory_order_relaxed);
		made.record.item = a_item;
		made.record.made = made.record.last = PlaceOf(*a_item);
		made.record.bytes = static_cast<std::uint32_t>(a_item->Bytes());
		made.record.frame = FrameNow();
		made.record.maker = a_maker;
		Get().created.Push(std::move(made));
	}

	void EndFrame()
	{
		auto* pool = RenderGraphRuntime::Get().GeometryPool();
		if (!pool)
			return;
		auto& ledger = Get();
		const auto start = std::chrono::steady_clock::now();
		const auto frame = FrameNow();
		// Started before anything is filed, so no move of filed geometry is older than the cursor.
		if (!ledger.started) {
			ledger.cursor = pool->MovesEnd();
			ledger.started = true;
		}
		ledger.created.Drain([&](New&& a_new) { ledger.records.insert_or_assign(a_new.contents, std::move(a_new.record)); });
		std::uint64_t batch = 0;
		const bool complete = pool->ReadMoves(ledger.cursor, [&](const org::RangeMoves& a_moves) {
			batch = a_moves.sequence;
			for (const auto contents : a_moves.contents)
				Follow(ledger, contents, frame, batch);
		});
		if (!complete) {
			++ledger.costs.movesMissed;
			std::vector<std::uint64_t> all;
			all.reserve(ledger.records.size());
			for (const auto& [contents, record] : ledger.records)
				all.push_back(contents);
			for (const auto contents : all)
				Follow(ledger, contents, frame, ledger.cursor);
		}
		for (std::size_t i = 0; i < kPrunedPerFrame && !ledger.records.empty(); ++i) {
			if (ledger.pruned >= ledger.records.size())
				ledger.pruned = 0;
			const auto it = ledger.records.begin() + static_cast<std::ptrdiff_t>(ledger.pruned);
			if (it->second.item.expired())
				ledger.records.erase(it);  // the last record takes its place
			else
				++ledger.pruned;
		}
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		++ledger.costs.frames;
		ledger.costs.frameMs += ms;
		ledger.costs.longestFrameMs = std::max(ledger.costs.longestFrameMs, ms);
	}

	std::optional<Record> Find(std::uint64_t a_contents)
	{
		auto& ledger = Get();
		const auto it = ledger.records.find(a_contents);
		return it == ledger.records.end() ? std::nullopt : std::optional(it->second);
	}

	std::vector<KindCensus> Census()
	{
		std::map<std::string_view, KindCensus> kinds;
		std::set<std::pair<std::uint64_t, std::uint32_t>> seen;
		for (const auto& [contents, record] : Get().records) {
			const auto item = record.item.lock();
			if (!item)
				continue;
			auto& kind = kinds[item->Kind()];
			++kind.buffers;
			kind.bytes += record.bytes;
			if (!record.rewritten && !seen.emplace(record.checksum, record.bytes).second) {
				++kind.copies;
				kind.copyBytes += record.bytes;
			}
		}
		std::vector<KindCensus> result;
		for (auto& [name, kind] : kinds) {
			kind.kind = name;
			result.push_back(std::move(kind));
		}
		std::ranges::sort(result, std::greater{}, &KindCensus::bytes);
		return result;
	}

	std::vector<Move> Moves(std::uint64_t& a_lost)
	{
		return Get().moves.Read(a_lost);
	}

	Costs GetCosts()
	{
		auto& ledger = Get();
		auto costs = ledger.costs;
		costs.created = createdCount.load(std::memory_order_relaxed);
		costs.createdBytes = createdBytes.load(std::memory_order_relaxed);
		costs.checksumMs = checksumNanoseconds.load(std::memory_order_relaxed) / 1e6;
		costs.records = ledger.records.size();
		costs.memoryBytes = decltype(ledger.moves)::Bytes() + ledger.records.bucket_count() * 8 + ledger.records.values().capacity() * sizeof(std::pair<std::uint64_t, Record>) +
		                    4096 * (sizeof(New) + 8);
		return costs;
	}
}
