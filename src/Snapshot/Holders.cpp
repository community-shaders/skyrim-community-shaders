#include "Snapshot/Holders.h"

#include "Utils/Switches.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace Snapshot::Holders
{
	namespace
	{
		// A side that has not answered a census this long after it was asked is written as unanswered: the render side of plain D3D11,
		// or a scene lane that never started.
		constexpr std::uint64_t kAnswerTimeoutMs = 2000;
		// The settle check counts every this many main-thread ticks, and gives up after this many render frames. Without render frames
		// (a render side that stopped) it gives up after the tick limit.
		constexpr std::uint64_t kSettleEveryTicks = 30;
		constexpr std::uint64_t kSettleDeadlineFrames = 600;
		constexpr std::uint64_t kSettleDeadlineTicks = 3600;
		constexpr std::size_t kScopes = 2;

		struct Answer
		{
			Count count;
			bool answered = false;
		};

		// Rows are only ever appended: a registration fills its place, then publishes the count, so a count reads the rows it sees
		// without a lock. Start-up registers them all, but a feature's Install may come after a request began.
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

		/** @brief One count of the table in progress: each side fills its rows at its safe point. */
		struct Request
		{
			std::mutex lock;
			std::atomic<std::uint64_t> pending{ 0 };  // the serial being answered; 0 while none is
			std::uint64_t serial = 0;
			std::vector<Answer> answers;
			std::array<bool, kSides> sideAnswered{};
			std::uint64_t startTick = 0;
			// The census's file; the settle check's bound and the record check's result.
			std::filesystem::path file;
			std::shared_ptr<const void> keep;  // RequestCensus's, until the file is written
			Bound bound = Bound::World;
			RecordCheck records;
			bool recordsAnswered = false;
		};

		// Never destroyed: a side may service after the process's static destructors began.
		Request& Census()
		{
			static auto* request = new Request();
			return *request;
		}
		Request& Settle()
		{
			static auto* request = new Request();
			return *request;
		}

		std::atomic<std::uint64_t> g_serials{ 0 };
		std::atomic<bool> g_written{ true };
		std::array<std::atomic<void (*)()>, kSides> g_wakers{};
		std::array<std::atomic<RecordCheck (*)()>, kSides> g_recordChecks{};
		constexpr std::size_t kDrains = 8;
		std::array<std::array<std::atomic<void (*)()>, kDrains>, kSides> g_outOfWorldDrains{};

		std::array<std::atomic<std::uint64_t>, kScopes> g_epochs{};
		std::array<std::array<std::atomic<std::uint64_t>, kSides>, kScopes> g_ended{};
		std::array<std::atomic<std::uint64_t>, kScopes> g_settled{};  // the newest epoch whose settle check finished

		// The settle check's state. Main thread, except renderFrames.
		struct SettleState
		{
			bool active = false;
			Scope scope = Scope::World;
			std::uint64_t epoch = 0;
			std::uint64_t ticks = 0;
			std::uint64_t startFrame = 0;
		};
		SettleState g_settle;
		std::atomic<std::uint64_t> g_renderFrames{ 0 };

		// Each side's service looks at its rows every kWatchEvery calls, and an Any row on the Game side's.
		constexpr std::uint64_t kWatchEvery = 60;
		constexpr std::uint64_t kStuckFrames = 600;
		struct Watch
		{
			std::uint64_t oldest = 0, since = 0;
			bool stuckLogged = false, overLogged = false;
		};
		// A row's watch is only touched by the service of the side that counts it.
		std::array<Watch, kMaxRows> g_watches{};
		std::array<std::uint64_t, kSides> g_watchCalls{};

		std::size_t Index(Side a_side)
		{
			return static_cast<std::size_t>(a_side);
		}

		std::size_t Index(Scope a_scope)
		{
			return static_cast<std::size_t>(a_scope);
		}

		Bound BoundOf(Scope a_scope)
		{
			return a_scope == Scope::World ? Bound::World : Bound::Load;
		}

		/** @brief Counts a_side's rows into a_answers; a settle request only those bound to its scope. */
		void CountSide(const Request& a_request, Side a_side, std::vector<Answer>& a_answers, bool a_settle)
		{
			const auto& table = Rows();
			const auto& rows = table.rows;
			const std::size_t size = table.size.load(std::memory_order_acquire);
			for (std::size_t i = 0; i < size && i < a_answers.size(); ++i) {
				if (rows[i].side != a_side || (a_settle && rows[i].bound != a_request.bound))
					continue;
				a_answers[i].count = rows[i].count ? rows[i].count() : Count{};
				a_answers[i].answered = true;
			}
		}

		void Write(const std::filesystem::path& a_file, const std::vector<Answer>& a_answers, const std::array<bool, kSides>& a_sideAnswered)
		{
			nlohmann::json rows = nlohmann::json::array();
			const auto& table = Rows();
			const std::size_t size = table.size.load(std::memory_order_acquire);
			for (std::size_t i = 0; i < size && i < a_answers.size(); ++i) {
				const auto& row = table.rows[i];
				nlohmann::json entry{
					{ "name", row.name },
					{ "bound", Name(row.bound) },
					{ "side", Name(row.side) },
					{ "items", a_answers[i].count.items },
					{ "bytes", a_answers[i].count.bytes },
					{ "oldest", a_answers[i].count.oldest },
				};
				if (row.limit)
					entry["limit"] = row.limit;
				if (row.maxItems)
					entry["maxItems"] = row.maxItems;
				if (row.varies)
					entry["varies"] = row.varies;
				if (row.holds)
					entry["holds"] = row.holds;
				if (!a_answers[i].answered)
					entry["answered"] = false;
				rows.push_back(std::move(entry));
			}
			nlohmann::json unanswered = nlohmann::json::array();
			for (std::size_t s = 0; s < kSides; ++s)
				if (!a_sideAnswered[s])
					unanswered.push_back(Name(static_cast<Side>(s)));
			const nlohmann::json epochs{ { "load", Epoch(Scope::Load) }, { "world", Epoch(Scope::World) } };
			const nlohmann::json root{ { "rows", std::move(rows) }, { "unanswered", std::move(unanswered) }, { "epochs", epochs } };
			std::error_code error;
			std::filesystem::create_directories(a_file.parent_path(), error);
			std::ofstream out(a_file, std::ios::binary | std::ios::trunc);
			out << root.dump(1, '\t');
			if (out)
				logger::info("[HOLDERS] census written to {}", a_file.string());
			else
				logger::warn("[HOLDERS] census could not be written to {}", a_file.string());
		}

		bool AllAnswered(const Request& a_request)
		{
			for (std::size_t s = 0; s < kSides; ++s)
				if (!a_request.sideAnswered[s])
					return false;
			return true;
		}

		/** @brief Writes the pending census once every side answered or the timeout passed. Called with its lock held. */
		void FinishCensusIfDone(Request& a_request, std::unique_lock<std::mutex>& a_held)
		{
			if (!AllAnswered(a_request) && GetTickCount64() - a_request.startTick < kAnswerTimeoutMs)
				return;
			auto file = std::move(a_request.file);
			const auto keep = std::move(a_request.keep);
			auto answers = std::move(a_request.answers);
			const auto sides = a_request.sideAnswered;
			a_request.pending.store(0, std::memory_order_release);
			a_held.unlock();
			Write(file, answers, sides);
			g_written.store(true, std::memory_order_release);
		}

		/** @brief Starts a count: Any rows now, the other sides at their safe points. Returns false while one is pending. */
		bool Start(Request& a_request, bool a_settle, Bound a_bound, std::filesystem::path a_file, std::shared_ptr<const void> a_keep = {})
		{
			{
				std::unique_lock held(a_request.lock);
				if (a_settle && a_request.pending.load(std::memory_order_relaxed))
					return false;
				a_request.serial = g_serials.fetch_add(1, std::memory_order_relaxed) + 1;
				a_request.file = std::move(a_file);
				a_request.keep = std::move(a_keep);
				a_request.bound = a_bound;
				a_request.records = {};
				a_request.recordsAnswered = false;
				a_request.answers.assign(Rows().size.load(std::memory_order_acquire), Answer{});
				a_request.sideAnswered = {};
				a_request.startTick = GetTickCount64();
				CountSide(a_request, Side::Any, a_request.answers, a_settle);
				a_request.sideAnswered[Index(Side::Any)] = true;
				a_request.pending.store(a_request.serial, std::memory_order_release);
			}
			for (auto& wake : g_wakers)
				if (auto* fn = wake.load(std::memory_order_acquire))
					fn();
			return true;
		}

		/** @brief Answers a_request with a_side's rows, if it is pending and the side has not answered. */
		void AnswerRequest(Request& a_request, Side a_side, bool a_settle)
		{
			const auto serial = a_request.pending.load(std::memory_order_acquire);
			if (!serial)
				return;
			std::unique_lock held(a_request.lock);
			if (a_request.serial != serial || a_request.pending.load(std::memory_order_relaxed) != serial)
				return;
			if (!a_request.sideAnswered[Index(a_side)]) {
				// The counts take the holders' own locks, never this one's, so counting under it cannot invert an order.
				CountSide(a_request, a_side, a_request.answers, a_settle);
				a_request.sideAnswered[Index(a_side)] = true;
				if (a_settle)
					if (auto* check = g_recordChecks[Index(a_side)].load(std::memory_order_acquire)) {
						a_request.records = check();
						a_request.recordsAnswered = true;
					}
			}
			if (!a_settle)
				FinishCensusIfDone(a_request, held);
		}

		const char* ScopeName(Scope a_scope)
		{
			return a_scope == Scope::World ? "world" : "load";
		}

		/** @brief Runs a_side's ends for a_scope's rows in their order, each function once. */
		void RunSideEnds(Scope a_scope, Side a_side)
		{
			const auto bound = BoundOf(a_scope);
			const auto& table = Rows();
			const std::size_t size = table.size.load(std::memory_order_acquire);
			std::vector<std::pair<EndOrder, void (*)()>> ends;
			for (std::size_t i = 0; i < size; ++i) {
				const auto& row = table.rows[i];
				if (row.bound != bound)
					continue;
				if (!row.end) {
					// Logged at each end: the row's holds have nothing that lets go of them.
					if (a_side == Side::Game)
						logger::error("[HOLDERS] {} is bound to the {} with no end", row.name, ScopeName(a_scope));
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

		bool HasEnds(Scope a_scope, Side a_side)
		{
			const auto bound = BoundOf(a_scope);
			const auto& table = Rows();
			const std::size_t size = table.size.load(std::memory_order_acquire);
			for (std::size_t i = 0; i < size; ++i)
				if (table.rows[i].bound == bound && table.rows[i].end && table.rows[i].endSide == a_side)
					return true;
			return false;
		}

		/** @brief The newest epoch at which the scope ended, 0 before its first end. */
		std::uint64_t NewestEnd(Scope a_scope)
		{
			const auto epoch = Epoch(a_scope);
			return epoch & 1 ? epoch - 1 : epoch;
		}

		bool HasRows(Bound a_bound)
		{
			const auto& table = Rows();
			const std::size_t size = table.size.load(std::memory_order_acquire);
			for (std::size_t i = 0; i < size; ++i)
				if (table.rows[i].bound == a_bound)
					return true;
			return false;
		}

		void FinishSettle()
		{
			g_settled[Index(g_settle.scope)].store(g_settle.epoch, std::memory_order_release);
			g_settle.active = false;
		}

		/** @brief Main thread, at the engine lane's drain: the settle check's step. */
		void StepSettle()
		{
			if (!g_settle.active)
				return;
			auto& state = g_settle;
			const auto scope = state.scope;
			// A newer begin or end replaced the scope this check watches.
			if (Epoch(scope) != state.epoch) {
				FinishSettle();
				return;
			}
			++state.ticks;
			const std::uint64_t frames = g_renderFrames.load(std::memory_order_relaxed) - state.startFrame;
			const bool late = frames >= kSettleDeadlineFrames || state.ticks >= kSettleDeadlineTicks;
			auto& request = Settle();
			// The count in flight: evaluate it once every side answered.
			if (request.pending.load(std::memory_order_acquire)) {
				std::unique_lock held(request.lock);
				if (!AllAnswered(request) && !late)
					return;
				request.pending.store(0, std::memory_order_release);
				const auto& table = Rows();
				const std::size_t size = std::min(table.size.load(std::memory_order_acquire), request.answers.size());
				bool zero = AllAnswered(request);
				for (std::size_t i = 0; i < size; ++i)
					if (table.rows[i].bound == request.bound && request.answers[i].count.items)
						zero = false;
				const auto records = request.records;
				const bool recordsAnswered = request.recordsAnswered;
				const auto world = state.epoch / 2;
				if (zero) {
					logger::info("[HOLDERS] {} {} released in {} frames", ScopeName(scope), world, frames);
				} else if (late) {
					for (std::size_t i = 0; i < size; ++i) {
						const auto& row = table.rows[i];
						const auto& answer = request.answers[i];
						if (row.bound != request.bound)
							continue;
						if (!answer.answered)
							logger::error("[HOLDERS] held past {} end: {} was not counted (side {} did not answer)", ScopeName(scope), row.name, Name(row.side));
						else if (answer.count.items)
							logger::error("[HOLDERS] held past {} end: {} {} items, {} bytes (oldest {})", ScopeName(scope), row.name, answer.count.items, answer.count.bytes,
								answer.count.oldest);
					}
				} else {
					return;
				}
				if (recordsAnswered && (records.pinsWithoutRecord || records.recordsWithoutPin))
					logger::error("[HOLDERS] record mismatch: {} pins without a record, {} records without a pin", records.pinsWithoutRecord, records.recordsWithoutPin);
				held.unlock();
				FinishSettle();
				return;
			}
			// Every side must have run its ends first.
			bool ended = true;
			for (const auto side : { Side::Game, Side::Render, Side::SceneLane })
				ended = ended && Ended(scope, side) == state.epoch;
			if (!ended) {
				if (late) {
					for (const auto side : { Side::Game, Side::Render, Side::SceneLane })
						if (Ended(scope, side) != state.epoch)
							logger::error("[HOLDERS] held past {} end: side {} did not run its ends for {} {}", ScopeName(scope), Name(side), ScopeName(scope), state.epoch / 2);
					FinishSettle();
				}
				return;
			}
			if (state.ticks % kSettleEveryTicks == 0 || late)
				Start(request, true, BoundOf(scope), {});
		}
	}

	bool Register(const Row& a_row)
	{
		auto& table = Rows();
		const std::scoped_lock held(table.lock);
		const std::size_t at = table.size.load(std::memory_order_relaxed);
		if (at >= kMaxRows) {
			// Never at start-up, where the logger may not exist yet: only a table grown past its size gets here.
			logger::error("[HOLDERS] the table is full: {} was not registered", a_row.name);
			return false;
		}
		table.rows[at] = a_row;
		table.size.store(at + 1, std::memory_order_release);
		return true;
	}

	namespace
	{
		/** @brief a_side's service: logs a watched queue whose oldest item stays, and a row past its maxItems. */
		void WatchRows(Side a_side)
		{
			if (++g_watchCalls[Index(a_side)] % kWatchEvery)
				return;
			const auto now = g_renderFrames.load(std::memory_order_relaxed);
			const auto& table = Rows();
			const std::size_t size = table.size.load(std::memory_order_acquire);
			for (std::size_t i = 0; i < size; ++i) {
				const auto& row = table.rows[i];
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
					logger::error("[HOLDERS] stuck release: {} oldest {} for {} render frames, {} items", row.name, oldest, now - watch.since, count.items);
				}
			}
		}
	}

	void Service(Side a_side)
	{
		WatchRows(a_side);
		if (a_side == Side::Render)
			g_renderFrames.fetch_add(1, std::memory_order_relaxed);
		if (!Open(Scope::World))
			for (auto& drain : g_outOfWorldDrains[Index(a_side)])
				if (auto* run = drain.load(std::memory_order_acquire))
					run();
		AnswerRequest(Census(), a_side, false);
		AnswerRequest(Settle(), a_side, true);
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

	void SetWaker(Side a_side, void (*a_wake)())
	{
		g_wakers[Index(a_side)].store(a_wake, std::memory_order_release);
	}

	void SetRecordCheck(Side a_side, RecordCheck (*a_check)())
	{
		g_recordChecks[Index(a_side)].store(a_check, std::memory_order_release);
	}

	void RequestCensus(std::filesystem::path a_file, std::shared_ptr<const void> a_keep)
	{
		g_written.store(false, std::memory_order_release);
		Start(Census(), false, Bound::World, std::move(a_file), std::move(a_keep));
	}

	bool CensusWritten()
	{
		return g_written.load(std::memory_order_acquire);
	}

	std::uint64_t Epoch(Scope a_scope)
	{
		return g_epochs[Index(a_scope)].load(std::memory_order_acquire);
	}

	bool Open(Scope a_scope)
	{
		return Epoch(a_scope) & 1;
	}

	void Begin(Scope a_scope)
	{
		auto& epoch = g_epochs[Index(a_scope)];
		std::uint64_t now = epoch.load(std::memory_order_acquire);
		for (;;) {
			const bool open = now & 1;
			if (open && a_scope == Scope::World)
				return;
			if (epoch.compare_exchange_weak(now, now + (open ? 2 : 1), std::memory_order_acq_rel))
				return;
		}
	}

	bool Left(Scope a_scope)
	{
		const auto epoch = Epoch(a_scope);
		return epoch && !(epoch & 1);
	}

	std::uint64_t WorldStamp()
	{
		return Epoch(Scope::World);
	}

	bool Current(std::uint64_t a_stamp)
	{
		const auto epoch = Epoch(Scope::World);
		return a_stamp == epoch && (epoch & 1 || epoch == 0);
	}

	bool End(Scope a_scope)
	{
		auto& epoch = g_epochs[Index(a_scope)];
		std::uint64_t now = epoch.load(std::memory_order_acquire);
		do {
			if (!(now & 1))
				return false;
		} while (!epoch.compare_exchange_weak(now, now + 1, std::memory_order_acq_rel));
		const std::uint64_t ended = now + 1;
		RunSideEnds(a_scope, Side::Game);
		g_ended[Index(a_scope)][Index(Side::Game)].store(ended, std::memory_order_release);
		// The scene lane runs only when woken; the render side runs every frame.
		if (HasEnds(a_scope, Side::SceneLane))
			if (auto* wake = g_wakers[Index(Side::SceneLane)].load(std::memory_order_acquire))
				wake();
		// A scope with no rows has nothing to settle.
		if (!HasRows(BoundOf(a_scope))) {
			g_settled[Index(a_scope)].store(ended, std::memory_order_release);
			return true;
		}
		g_settle = { .active = true, .scope = a_scope, .epoch = ended, .ticks = 0, .startFrame = g_renderFrames.load(std::memory_order_relaxed) };
		Settle().pending.store(0, std::memory_order_release);
		return true;
	}

	bool RunEnds(Scope a_scope, Side a_side)
	{
		const auto newest = NewestEnd(a_scope);
		auto& ended = g_ended[Index(a_scope)][Index(a_side)];
		if (!newest || ended.load(std::memory_order_acquire) >= newest)
			return false;
		// The other sides' ends follow the Game side's, which End runs after raising the epoch.
		if (a_side != Side::Game && Ended(a_scope, Side::Game) < newest)
			return false;
		RunSideEnds(a_scope, a_side);
		ended.store(newest, std::memory_order_release);
		return true;
	}

	bool EndsDue(Scope a_scope, Side a_side)
	{
		const auto newest = NewestEnd(a_scope);
		return newest && Ended(a_scope, a_side) < newest && (a_side == Side::Game || Ended(a_scope, Side::Game) >= newest);
	}

	std::uint64_t Ended(Scope a_scope, Side a_side)
	{
		return g_ended[Index(a_scope)][Index(a_side)].load(std::memory_order_acquire);
	}

	bool Settled(Scope a_scope)
	{
		const auto epoch = Epoch(a_scope);
		return epoch && !(epoch & 1) && g_settled[Index(a_scope)].load(std::memory_order_acquire) == epoch;
	}

	std::uint64_t StressFrames()
	{
		static const std::uint64_t frames = Switches::Number("CS_HOLDERS_STRESS", 0);
		return frames;
	}

	bool WorldEnding()
	{
		const auto epoch = Epoch(Scope::World);
		return epoch && !(epoch & 1) && Ended(Scope::World, Side::Render) != epoch;
	}

	const char* Name(Bound a_bound)
	{
		switch (a_bound) {
		case Bound::Frame:
			return "Frame";
		case Bound::Load:
			return "Load";
		case Bound::World:
			return "World";
		case Bound::Record:
			return "Record";
		case Bound::Process:
			return "Process";
		}
		return "?";
	}

	const char* Name(Side a_side)
	{
		switch (a_side) {
		case Side::Game:
			return "Game";
		case Side::Render:
			return "Render";
		case Side::SceneLane:
			return "SceneLane";
		case Side::Any:
			return "Any";
		}
		return "?";
	}
}
