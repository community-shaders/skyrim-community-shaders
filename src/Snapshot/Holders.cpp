#include "Snapshot/Holders.h"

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
		// A side that has not answered a request this long after it was made is written as unanswered: the render side of plain D3D11,
		// or a scene lane that never started.
		constexpr std::uint64_t kAnswerTimeoutMs = 2000;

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

		struct Request
		{
			std::mutex lock;
			std::uint64_t serial = 0;
			std::filesystem::path file;
			std::vector<Answer> answers;
			std::array<bool, kSides> sideAnswered{};
			std::uint64_t startTick = 0;
		};

		// Never destroyed: a side may service after the process's static destructors began.
		Request& Pending()
		{
			static auto* request = new Request();
			return *request;
		}

		// The pending request's serial; 0 while none is pending.
		std::atomic<std::uint64_t> g_pending{ 0 };
		std::atomic<std::uint64_t> g_serials{ 0 };
		std::atomic<bool> g_written{ true };
		std::array<std::atomic<void (*)()>, kSides> g_wakers{};

		std::size_t Index(Side a_side)
		{
			return static_cast<std::size_t>(a_side);
		}

		/** @brief Counts a_side's rows into a_answers. */
		void CountSide(Side a_side, std::vector<Answer>& a_answers)
		{
			const auto& table = Rows();
			const auto& rows = table.rows;
			const std::size_t size = table.size.load(std::memory_order_acquire);
			for (std::size_t i = 0; i < size && i < a_answers.size(); ++i) {
				if (rows[i].side != a_side)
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
			const nlohmann::json root{ { "rows", std::move(rows) }, { "unanswered", std::move(unanswered) } };
			std::error_code error;
			std::filesystem::create_directories(a_file.parent_path(), error);
			std::ofstream out(a_file, std::ios::binary | std::ios::trunc);
			out << root.dump(1, '\t');
			if (out)
				logger::info("[HOLDERS] census written to {}", a_file.string());
			else
				logger::warn("[HOLDERS] census could not be written to {}", a_file.string());
		}

		/** @brief Writes the pending request once every side answered or the timeout passed. Called with the request's lock held. */
		void FinishIfDone(Request& a_request, std::unique_lock<std::mutex>& a_held)
		{
			bool all = true;
			for (std::size_t s = 0; s < kSides; ++s)
				all = all && a_request.sideAnswered[s];
			if (!all && GetTickCount64() - a_request.startTick < kAnswerTimeoutMs)
				return;
			auto file = std::move(a_request.file);
			auto answers = std::move(a_request.answers);
			const auto sides = a_request.sideAnswered;
			g_pending.store(0, std::memory_order_release);
			a_held.unlock();
			Write(file, answers, sides);
			g_written.store(true, std::memory_order_release);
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

	void Service(Side a_side)
	{
		const auto serial = g_pending.load(std::memory_order_acquire);
		if (!serial)
			return;
		auto& request = Pending();
		std::unique_lock held(request.lock);
		if (request.serial != serial || g_pending.load(std::memory_order_relaxed) != serial)
			return;
		if (!request.sideAnswered[Index(a_side)]) {
			// The counts take the holders' own locks, never this one's, so counting under it cannot invert an order.
			CountSide(a_side, request.answers);
			request.sideAnswered[Index(a_side)] = true;
		}
		FinishIfDone(request, held);
	}

	void SetWaker(Side a_side, void (*a_wake)())
	{
		g_wakers[Index(a_side)].store(a_wake, std::memory_order_release);
	}

	void RequestCensus(std::filesystem::path a_file)
	{
		auto& request = Pending();
		{
			std::unique_lock held(request.lock);
			request.serial = g_serials.fetch_add(1, std::memory_order_relaxed) + 1;
			request.file = std::move(a_file);
			request.answers.assign(Rows().size.load(std::memory_order_acquire), Answer{});
			request.sideAnswered = {};
			request.startTick = GetTickCount64();
			CountSide(Side::Any, request.answers);
			request.sideAnswered[Index(Side::Any)] = true;
			g_written.store(false, std::memory_order_release);
			g_pending.store(request.serial, std::memory_order_release);
		}
		for (auto& wake : g_wakers)
			if (auto* fn = wake.load(std::memory_order_acquire))
				fn();
	}

	bool CensusWritten()
	{
		return g_written.load(std::memory_order_acquire);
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
