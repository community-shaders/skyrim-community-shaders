#include "Snapshot/Holders.h"

#include "Snapshot/Publication.h"

#include <ORGModuleServices/Async/LatestSlot.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Snapshot::Holders
{
	namespace
	{
		// Then a side is written as unanswered: a render side that draws no frame, or a scene lane that never started.
		constexpr std::uint64_t kAnswerTimeoutMs = 2000;
		// In main-thread ticks. The deadline is in render frames, or in ticks when none are drawn.
		constexpr std::uint64_t kSettleEveryTicks = 30;
		constexpr std::uint64_t kSettleDeadlineFrames = 600;
		constexpr std::uint64_t kSettleDeadlineTicks = 3600;

		std::size_t Index(Side a_side) { return static_cast<std::size_t>(a_side); }

		// Rows are only appended, and the count is published after the row, so a count reads them without a lock.
		constexpr std::size_t kMaxRows = 512;
		struct Table
		{
			std::mutex lock;  // registrations only
			std::array<Row, kMaxRows> rows{};
			std::atomic<std::size_t> size{ 0 };
		};
		Table& Rows()
		{
			static auto* table = new Table();
			return *table;
		}

		std::span<const Row> Registered()
		{
			const auto& table = Rows();
			return { table.rows.data(), table.size.load(std::memory_order_acquire) };
		}

		constexpr std::array kAskedSides{ Side::Game, Side::Render, Side::SceneLane };

		/**
		 * @brief One count of the table. Each side counts its rows once, into its own places, and then marks itself answered. Only the counts of answered
		 * sides are read.
		 */
		struct Request
		{
			std::uint64_t serial = 0;
			std::uint64_t startTick = 0;
			bool settle = false;  // only the World rows and the record check
			std::filesystem::path file;
			std::shared_ptr<const void> keep;  // RequestCensus's, until the file is written
			std::vector<Count> counts;         // by row
			std::array<std::optional<RecordCheck>, kSides> records;
			std::array<std::atomic<bool>, kSides> answered{};
			std::atomic<bool> finished{ false };  // one thread evaluates it

			bool Answered(Side a_side) const { return answered[Index(a_side)].load(std::memory_order_acquire); }
			bool AllAnswered() const
			{
				return std::ranges::all_of(answered, [](const auto& a_side) { return a_side.load(std::memory_order_acquire); });
			}
		};

		using RequestSlot = org::async::LatestSlot<std::shared_ptr<Request>>;
		struct Inbox
		{
			RequestSlot census, settle;
		};
		// Never destroyed: a side may service after the process's static destructors began.
		std::array<Inbox, kSides>& Inboxes()
		{
			static auto* inboxes = new std::array<Inbox, kSides>();
			return *inboxes;
		}

		/** @brief The census in progress, for the sides that write files. The render side never takes this lock. */
		struct CensusState
		{
			std::mutex lock;
			std::shared_ptr<Request> current;
			std::atomic<std::uint64_t> requested{ 0 }, written{ 0 };  // serials
		};
		CensusState& Census()
		{
			static auto* census = new CensusState();
			return *census;
		}

		std::array<std::atomic<void (*)()>, kSides> g_wakers{};
		std::array<std::atomic<RecordCheck (*)()>, kSides> g_recordChecks{};
		constexpr std::size_t kDrains = 8;
		std::array<std::array<std::atomic<void (*)()>, kDrains>, kSides> g_outOfWorldDrains{};

		std::atomic<std::uint64_t> g_epoch{ 0 };
		std::array<std::atomic<std::uint64_t>, kSides> g_ended{};
		std::atomic<std::uint64_t> g_settled{ 0 };  // the newest epoch whose settle check finished

		// Main thread, except renderFrames.
		struct SettleState
		{
			bool active = false;
			std::uint64_t epoch = 0;
			std::uint64_t ticks = 0;
			std::uint64_t startFrame = 0;
			std::shared_ptr<Request> count;  // the count in flight, or null
		};
		SettleState g_settle;
		std::atomic<std::uint64_t> g_renderFrames{ 0 };

		// Each side's service looks at its rows every kWatchEvery calls. Game takes the Any rows.
		constexpr std::uint64_t kWatchEvery = 60;
		constexpr std::uint64_t kStuckFrames = 600;
		struct Watch
		{
			std::uint64_t oldest = 0, since = 0;
			bool stuckLogged = false, overLogged = false;
		};
		std::array<Watch, kMaxRows> g_watches{};
		std::array<std::uint64_t, kSides> g_watchCalls{};

		/** @brief A settle request counts only the rows bound to the world. */
		void CountSide(Request& a_request, Side a_side)
		{
			const auto& rows = Rows().rows;
			for (std::size_t i = 0; i < a_request.counts.size(); ++i)
				if (rows[i].side == a_side && rows[i].count && (!a_request.settle || rows[i].bound == Bound::World))
					a_request.counts[i] = rows[i].count();
			if (a_request.settle)
				if (auto* check = g_recordChecks[Index(a_side)].load(std::memory_order_acquire))
					a_request.records[Index(a_side)] = check();
			a_request.answered[Index(a_side)].store(true, std::memory_order_release);
		}

		void Write(const Request& a_request)
		{
			// Read once: a late side may still answer.
			std::array<bool, kSides> answered{};
			for (std::size_t s = 0; s < kSides; ++s)
				answered[s] = a_request.Answered(static_cast<Side>(s));
			nlohmann::json rows = nlohmann::json::array();
			for (std::size_t i = 0; i < a_request.counts.size(); ++i) {
				const auto& row = Rows().rows[i];
				const auto count = answered[Index(row.side)] ? a_request.counts[i] : Count{};
				nlohmann::json entry{ { "name", row.name }, { "bound", Name(row.bound) }, { "side", Name(row.side) }, { "items", count.items }, { "bytes", count.bytes },
					{ "oldest", count.oldest } };
				if (row.limit)
					entry["limit"] = row.limit;
				if (row.maxItems)
					entry["maxItems"] = row.maxItems;
				if (row.varies)
					entry["varies"] = row.varies;
				if (row.holds)
					entry["holds"] = row.holds;
				if (row.who)
					if (auto who = row.who(); !who.empty())
						entry["who"] = std::move(who);
				if (!answered[Index(row.side)])
					entry["answered"] = false;
				rows.push_back(std::move(entry));
			}
			nlohmann::json unanswered = nlohmann::json::array();
			for (std::size_t s = 0; s < kSides; ++s)
				if (!answered[s])
					unanswered.push_back(Name(static_cast<Side>(s)));
			const nlohmann::json epochs{ { "loads", LoadEpoch() }, { "world", WorldStamp() } };
			const nlohmann::json root{ { "rows", std::move(rows) }, { "unanswered", std::move(unanswered) }, { "epochs", epochs } };
			std::error_code error;
			std::filesystem::create_directories(a_request.file.parent_path(), error);
			std::ofstream out(a_request.file, std::ios::binary | std::ios::trunc);
			out << root.dump(1, '\t');
			if (out)
				logger::info("[HOLDERS] census written to {}", a_request.file.string());
			else
				logger::warn("[HOLDERS] census could not be written to {}", a_request.file.string());
		}

		/** @brief Not on the render side. */
		void FinishCensus()
		{
			auto& census = Census();
			if (census.requested.load(std::memory_order_acquire) == census.written.load(std::memory_order_acquire))
				return;
			std::shared_ptr<Request> request;
			{
				const std::scoped_lock held(census.lock);
				request = census.current;
			}
			if (!request || (!request->AllAnswered() && GetTickCount64() - request->startTick < kAnswerTimeoutMs) || request->finished.exchange(true))
				return;
			Write(*request);
			const std::scoped_lock held(census.lock);
			request->keep.reset();
			census.written.store((std::max)(census.written.load(std::memory_order_relaxed), request->serial), std::memory_order_release);
			if (census.current == request)
				census.current.reset();
		}

		std::shared_ptr<Request> MakeRequest(bool a_settle)
		{
			auto request = std::make_shared<Request>();
			request->settle = a_settle;
			request->startTick = GetTickCount64();
			request->counts.resize(Rows().size.load(std::memory_order_acquire));
			CountSide(*request, Side::Any);
			return request;
		}

		/** @brief The sides that wait to be woken need WakeSides after. */
		void Post(const std::shared_ptr<Request>& a_request)
		{
			for (const auto side : kAskedSides) {
				auto& inbox = Inboxes()[Index(side)];
				(a_request->settle ? inbox.settle : inbox.census).Post(std::make_unique<std::shared_ptr<Request>>(a_request));
			}
		}

		void WakeSides()
		{
			for (auto& wake : g_wakers)
				if (auto* fn = wake.load(std::memory_order_acquire))
					fn();
		}

		/** @brief Runs a_side's ends in their order, each function once. */
		void RunSideEnds(Side a_side)
		{
			std::vector<std::pair<EndOrder, void (*)()>> ends;
			for (const auto& row : Registered()) {
				if (row.bound != Bound::World)
					continue;
				if (!row.end) {
					if (a_side == Side::Game)
						logger::error("[HOLDERS] {} is bound to the world with no end", row.name);
					continue;
				}
				if (row.endSide == a_side)
					ends.emplace_back(row.order, row.end);
			}
			std::ranges::stable_sort(ends, {}, &std::pair<EndOrder, void (*)()>::first);
			std::vector<void (*)()> ran;
			for (const auto& [order, end] : ends)
				if (std::ranges::find(ran, end) == ran.end()) {
					ran.push_back(end);
					end();
				}
		}

		bool HasEnds(Side a_side)
		{
			return std::ranges::any_of(Registered(), [&](const Row& a_row) { return a_row.bound == Bound::World && a_row.end && a_row.endSide == a_side; });
		}

		/** @brief The newest end if a_side has still to run its ends for it, else 0. The other sides wait for the Game side's. */
		std::uint64_t DueEnd(Side a_side)
		{
			const auto newest = WorldStamp() & ~std::uint64_t(1);
			const bool due = Ended(a_side) < newest && (a_side == Side::Game || Ended(Side::Game) >= newest);
			return due ? newest : 0;
		}

		void FinishSettle()
		{
			g_settled.store(g_settle.epoch, std::memory_order_release);
			g_settle = {};
		}

		void LogHeld(const Request& a_request)
		{
			for (std::size_t i = 0; i < a_request.counts.size(); ++i) {
				const auto& row = Rows().rows[i];
				if (row.bound != Bound::World)
					continue;
				if (!a_request.Answered(row.side))
					logger::error("[HOLDERS] held past world end: {} was not counted (side {} did not answer)", row.name, Name(row.side));
				else if (const auto& count = a_request.counts[i]; count.items)
					logger::error("[HOLDERS] held past world end: {} {} items, {} bytes (oldest {})", row.name, count.items, count.bytes, count.oldest);
			}
		}

		/** @brief Main thread, at the engine lane's drain. */
		void StepSettle()
		{
			if (!g_settle.active)
				return;
			auto& state = g_settle;
			// A newer world began.
			if (WorldStamp() != state.epoch) {
				FinishSettle();
				return;
			}
			++state.ticks;
			const std::uint64_t frames = g_renderFrames.load(std::memory_order_relaxed) - state.startFrame;
			const bool late = frames >= kSettleDeadlineFrames || state.ticks >= kSettleDeadlineTicks;
			if (state.count) {
				const auto& request = *state.count;
				const bool all = request.AllAnswered();
				if (!all && !late)
					return;
				const bool zero = all && std::ranges::all_of(request.counts, [](const Count& a_count) { return !a_count.items; });
				if (!zero && !late) {
					state.count.reset();
					return;
				}
				if (zero)
					logger::info("[HOLDERS] world {} released in {} frames", state.epoch / 2, frames);
				else
					LogHeld(request);
				for (std::size_t s = 0; s < kSides; ++s)
					if (request.Answered(static_cast<Side>(s)))
						if (const auto& records = request.records[s]; records && (records->pinsWithoutRecord || records->recordsWithoutPin))
							logger::error("[HOLDERS] record mismatch: {} pins without a record, {} records without a pin", records->pinsWithoutRecord, records->recordsWithoutPin);
				FinishSettle();
				return;
			}
			const auto ran = [&](Side a_side) { return Ended(a_side) == state.epoch; };
			if (!std::ranges::all_of(kAskedSides, ran)) {
				if (!late)
					return;
				for (const auto side : kAskedSides)
					if (!ran(side))
						logger::error("[HOLDERS] held past world end: side {} did not run its ends for world {}", Name(side), state.epoch / 2);
				FinishSettle();
				return;
			}
			if (state.ticks % kSettleEveryTicks == 0 || late) {
				state.count = MakeRequest(true);
				Post(state.count);
				WakeSides();
			}
		}

		void WatchRows(Side a_side)
		{
			if (++g_watchCalls[Index(a_side)] % kWatchEvery)
				return;
			const auto now = g_renderFrames.load(std::memory_order_relaxed);
			const auto rows = Registered();
			for (std::size_t i = 0; i < rows.size(); ++i) {
				const auto& row = rows[i];
				if ((!row.watch && !row.maxItems) || !row.count || (row.side == Side::Any ? Side::Game : row.side) != a_side)
					continue;
				const auto count = row.count();
				auto& watch = g_watches[i];
				if (row.maxItems && count.items > row.maxItems && !watch.overLogged) {
					watch.overLogged = true;
					logger::error("[HOLDERS] over limit: {} {} items, limit {}", row.name, count.items, row.maxItems);
				}
				if (!row.watch)
					continue;
				const std::uint64_t oldest = count.items ? count.oldest : 0;
				if (!oldest || oldest != watch.oldest) {
					watch.oldest = oldest;
					watch.since = now;
					watch.stuckLogged = false;
				} else if (!watch.stuckLogged && now - watch.since >= kStuckFrames) {
					watch.stuckLogged = true;
					logger::error("[HOLDERS] stuck release: {} oldest {} for {} render frames, {} items{}{}", row.name, oldest, now - watch.since, count.items, row.who ? "; " : "",
						row.who ? row.who() : std::string());
				}
			}
		}
	}

	bool Register(const Row& a_row)
	{
		auto& table = Rows();
		const std::scoped_lock held(table.lock);
		const std::size_t at = table.size.load(std::memory_order_relaxed);
		if (at >= kMaxRows) {
			// The logger exists: only a table grown past its size gets here, never at start-up.
			logger::error("[HOLDERS] the table is full: {} was not registered", a_row.name);
			return false;
		}
		table.rows[at] = a_row;
		table.size.store(at + 1, std::memory_order_release);
		return true;
	}

	void Service(Side a_side)
	{
		WatchRows(a_side);
		if (a_side == Side::Render)
			g_renderFrames.fetch_add(1, std::memory_order_relaxed);
		if (!WorldOpen())
			for (auto& drain : g_outOfWorldDrains[Index(a_side)])
				if (auto* run = drain.load(std::memory_order_acquire))
					run();
		auto& inbox = Inboxes()[Index(a_side)];
		for (auto* slot : { &inbox.census, &inbox.settle })
			if (const auto request = slot->Take())
				CountSide(**request, a_side);
		if (a_side != Side::Render)
			FinishCensus();
		if (a_side == Side::Game)
			StepSettle();
	}

	bool AddOutOfWorldDrain(Side a_side, void (*a_drain)())
	{
		for (auto& drain : g_outOfWorldDrains[Index(a_side)]) {
			void (*empty)() = nullptr;
			if (drain.compare_exchange_strong(empty, a_drain, std::memory_order_acq_rel))
				return true;
		}
		return false;
	}

	void SetWaker(Side a_side, void (*a_wake)()) { g_wakers[Index(a_side)].store(a_wake, std::memory_order_release); }

	void SetRecordCheck(Side a_side, RecordCheck (*a_check)()) { g_recordChecks[Index(a_side)].store(a_check, std::memory_order_release); }

	void RequestCensus(std::filesystem::path a_file, std::shared_ptr<const void> a_keep)
	{
		auto request = MakeRequest(false);
		request->file = std::move(a_file);
		request->keep = std::move(a_keep);
		auto& census = Census();
		{
			const std::scoped_lock held(census.lock);
			request->serial = census.requested.load(std::memory_order_relaxed) + 1;
			census.requested.store(request->serial, std::memory_order_release);
			census.current = request;
			Post(request);
		}
		WakeSides();
	}

	bool CensusWritten()
	{
		const auto& census = Census();
		return census.written.load(std::memory_order_acquire) == census.requested.load(std::memory_order_acquire);
	}

	std::uint64_t WorldStamp() { return g_epoch.load(std::memory_order_acquire); }

	bool WorldOpen() { return WorldStamp() & 1; }

	bool WorldLeft()
	{
		const auto epoch = WorldStamp();
		return epoch && !(epoch & 1);
	}

	void BeginWorld()
	{
		std::uint64_t now = g_epoch.load(std::memory_order_acquire);
		while (!(now & 1) && !g_epoch.compare_exchange_weak(now, now + 1, std::memory_order_acq_rel)) {}
	}

	bool Current(std::uint64_t a_stamp)
	{
		const auto epoch = WorldStamp();
		return a_stamp == epoch && (epoch & 1 || epoch == 0);
	}

	bool EndWorld()
	{
		std::uint64_t now = g_epoch.load(std::memory_order_acquire);
		do {
			if (!(now & 1))
				return false;
		} while (!g_epoch.compare_exchange_weak(now, now + 1, std::memory_order_acq_rel));
		const std::uint64_t ended = now + 1;
		RunSideEnds(Side::Game);
		g_ended[Index(Side::Game)].store(ended, std::memory_order_release);
		if (HasEnds(Side::SceneLane))
			if (auto* wake = g_wakers[Index(Side::SceneLane)].load(std::memory_order_acquire))
				wake();
		g_settle = { .active = true, .epoch = ended, .startFrame = g_renderFrames.load(std::memory_order_relaxed) };
		return true;
	}

	bool RunEnds(Side a_side)
	{
		const auto due = DueEnd(a_side);
		if (!due)
			return false;
		RunSideEnds(a_side);
		g_ended[Index(a_side)].store(due, std::memory_order_release);
		return true;
	}

	bool EndsDue(Side a_side) { return DueEnd(a_side) != 0; }

	std::uint64_t Ended(Side a_side) { return g_ended[Index(a_side)].load(std::memory_order_acquire); }

	bool Settled()
	{
		const auto epoch = WorldStamp();
		return epoch && !(epoch & 1) && g_settled.load(std::memory_order_acquire) == epoch;
	}

	const char* Name(Bound a_bound)
	{
		static constexpr std::array kNames{ "Frame", "World", "Record", "Process" };
		return kNames[static_cast<std::size_t>(a_bound)];
	}

	const char* Name(Side a_side)
	{
		static constexpr std::array kNames{ "Game", "Render", "SceneLane", "Any" };
		return kNames[Index(a_side)];
	}
}
