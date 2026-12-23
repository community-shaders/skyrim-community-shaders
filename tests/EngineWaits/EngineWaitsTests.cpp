// The engine trace without the game: this program's own imports are swapped, its threads wait, and the rows are read back.

#include <Windows.h>

#include "Scheduling/EngineTimeline.h"
#include "Scheduling/EngineTrace.h"
#include "Scheduling/ImportSwap.h"
#include "Scheduling/ImportWaits.h"

#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

using namespace Scheduling;

namespace
{
	int failures = 0;

	void Check(bool a_ok, std::string_view a_what)
	{
		if (a_ok)
			return;
		++failures;
		std::printf("FAILED: %.*s\n", static_cast<int>(a_what.size()), a_what.data());
	}

	double Ms(std::int64_t a_ticks)
	{
		LARGE_INTEGER frequency;
		::QueryPerformanceFrequency(&frequency);
		return 1000.0 * static_cast<double>(a_ticks) / static_cast<double>(frequency.QuadPart);
	}

	// ---- the arithmetic

	void Flattening()
	{
		using EngineTimeline::kNone;
		using EngineTimeline::Point;
		using EngineTimeline::Span;
		const auto span = [](std::int64_t a_start, std::int64_t a_end) { return Span{ { a_start, static_cast<std::uint64_t>(a_start * 10) }, { a_end, static_cast<std::uint64_t>(a_end * 10) } }; };
		const auto cut = [](std::int64_t a_at) { return Point{ a_at, static_cast<std::uint64_t>(a_at * 10) }; };
		// 0 holds 1 and 2; 3 spans the cut at 100; 4 begins before the first cut; 5 ends after the last; 6 is empty; 7 equals 1 and is the outer one.
		const std::vector<Span> spans{ span(10, 60), span(20, 30), span(40, 50), span(80, 120), span(-5, 5), span(190, 230), span(70, 70), span(20, 30) };
		const std::vector<Point> cuts{ cut(0), cut(100), cut(200) };
		std::map<std::pair<std::size_t, std::size_t>, std::int64_t> time;
		std::int64_t at = 0;
		bool ordered = true;
		std::uint64_t cycles = 0;
		EngineTimeline::Flatten(spans, cuts, [&](std::size_t a_interval, std::size_t a_span, const Point& a_start, const Point& a_end) {
			ordered = ordered && a_start.time == at && a_end.time > a_start.time;
			at = a_end.time;
			cycles += a_end.cycles - a_start.cycles;
			time[{ a_interval, a_span }] += a_end.time - a_start.time;
		});
		Check(ordered && at == 200 && cycles == 2000, "the pieces follow each other and fill the time between the cuts");
		std::map<std::size_t, std::int64_t> sums;
		for (const auto& [key, length] : time)
			sums[key.first] += length;
		Check(sums[0] == 100 && sums[1] == 100, "an interval's pieces add up to it");
		Check(time[{ 0, 0 }] == 30, "a part's time is its own, without the parts in it");
		Check(time[{ 0, 1 }] == 10 && !time.contains({ 0, 7 }), "of two equal spans the one written first is the inner");
		Check(time[{ 0, 2 }] == 10 && time[{ 0, 3 }] == 20 && time[{ 1, 3 }] == 20, "a span over a cut is split");
		Check(time[{ 0, 4 }] == 5 && time[{ 1, 5 }] == 10, "spans over the ends count inside them");
		Check(time[{ 0, kNone }] == 5 + 20 && time[{ 1, kNone }] == 70, "the rest is no span's");
		bool any = false;
		EngineTimeline::Flatten(spans, std::span(cuts).first(1), [&](auto&&...) { any = true; });
		Check(!any, "one cut makes no interval");
	}

	void Chaining()
	{
		using EngineTimeline::Run;
		// Sorted by end. The wait is 10 to 100.
		const std::vector<Run> runs{ { 0, 5 }, { 0, 30 }, { 20, 45 }, { 60, 80 }, { 50, 90 }, { 95, 120 } };
		std::vector<std::pair<std::size_t, std::int64_t>> pieces;
		std::int64_t sum = 0;
		const auto collect = [&](std::size_t a_run, std::int64_t a_length) {
			pieces.emplace_back(a_run, a_length);
			sum += a_length;
		};
		EngineTimeline::Chain(runs, 10, 100, collect);
		const std::vector<std::pair<std::size_t, std::int64_t>> expected{ { EngineTimeline::kWakeUp, 10 }, { 4, 40 }, { EngineTimeline::kBetween, 5 }, { 2, 25 },
			{ EngineTimeline::kBetween, 10 } };
		Check(sum == 90, "a chain's pieces add up to the wait");
		Check(pieces.size() == expected.size() && pieces == expected, "the chain follows the run that ended last");
		pieces.clear();
		sum = 0;
		EngineTimeline::Chain(std::span<const Run>{}, 10, 100, collect);
		Check(sum == 90 && pieces.size() == 1, "a wait with no run is one piece");
		Check(EngineTimeline::Overlap(0, 10, 5, 20) == 5 && EngineTimeline::Overlap(0, 5, 6, 9) == 0, "overlap");
		Check(EngineTimeline::Rank(100, 0.95) == 95 && EngineTimeline::Rank(1, 1.0) == 0, "rank");
	}

	// ---- the import swap

	std::atomic<int> ticks{ 0 };
	DWORD WINAPI Counted()
	{
		++ticks;
		return 7;
	}
	DWORD WINAPI Another() { return 9; }

	void Swapping()
	{
		const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
		const auto address = [](const wchar_t* a_module) { return reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(a_module), "GetCurrentProcessId")); };
		const std::vector<ImportSwap::Function> functions{ { "GetCurrentProcessId", { address(L"kernel32.dll"), address(L"kernelbase.dll") }, reinterpret_cast<void*>(&Counted) } };
		const auto real = ::GetCurrentProcessId();
		std::vector<ImportSwap::Found> found;
		Check(ImportSwap::Find(base, functions, found) && !found.empty() && !found[0].foreign, "the import is found");
		if (found.empty())
			return;
		MEMORY_BASIC_INFORMATION before{}, after{};
		::VirtualQuery(found[0].at, &before, sizeof(before));
		std::vector<ImportSwap::Slot> slots;
		Check(ImportSwap::Swap(found, functions, slots) == 0 && slots.size() == found.size(), "it is swapped, in a read-only page too");
		::VirtualQuery(found[0].at, &after, sizeof(after));
		Check(before.Protect == after.Protect && !(before.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)), "the page was read-only and is again");
		Check(::GetCurrentProcessId() == 7 && ticks == 1, "the call goes through ours");
		Check(ImportSwap::Restore(slots).empty() && ::GetCurrentProcessId() == real, "it is put back");

		// Another hook writes after us: its pointer stays, and the slot is reported.
		slots.clear();
		ImportSwap::Swap(found, functions, slots);
		void* was = nullptr;
		{
			const ImportSwap::Writable access(slots[0].at);
			ImportSwap::TryExchange(slots[0].at, reinterpret_cast<void*>(&Another), reinterpret_cast<void*>(&Counted), was);
		}
		Check(ImportSwap::Restore(slots).size() == 1 && ::GetCurrentProcessId() == 9, "a later hook's pointer is not overwritten");

		// It was there first: found by name, named, and left alone.
		found.clear();
		slots.clear();
		Check(ImportSwap::Find(base, functions, found) && !found.empty() && found[0].foreign, "another hook's import is found by its name");
		ImportSwap::Swap(found, functions, slots);
		Check(slots.empty() && ::GetCurrentProcessId() == 9, "and is left alone");
		{
			const ImportSwap::Writable access(found[0].at);
			ImportSwap::TryExchange(found[0].at, functions[0].from[0], reinterpret_cast<void*>(&Another), was);
		}
		Check(::GetCurrentProcessId() == real, "the test cleans up");

		// A write without the page's access faults inside the guarded call, not in the caller.
		Check(!ImportSwap::TryExchange(found[0].at, nullptr, functions[0].from[0], was), "a write to a read-only page fails quietly");
		std::vector<ImportSwap::Found> none;
		Check(!ImportSwap::Find(0x10000, functions, none) || none.empty(), "a base that is no module finds nothing");
	}

	// ---- the recorder

	void Spin(double a_ms)
	{
		for (const auto start = EngineTrace::Now(); Ms(EngineTrace::Now() - start) < a_ms;) {}
	}

	__declspec(noinline) void WaitHere(HANDLE a_event, DWORD a_ms) { ::WaitForSingleObject(a_event, a_ms); }

	void Recording()
	{
		using EngineTrace::Call;
		using EngineTrace::Part;
		using EngineTrace::Role;
		EngineTrace::Prepare(1.0f);
		ImportWaits::Swap([] { return true; });
		Check(ImportWaits::In() && ImportWaits::LastReport().imports > 0, "the imports are swapped");
		const HANDLE never = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
		WaitHere(never, 2);  // before the recording: no row

		std::atomic<bool> go{ false }, holds{ false }, late{ false };
		std::atomic<std::uint32_t> jobThread{ 0 };
		CRITICAL_SECTION section;
		::InitializeCriticalSection(&section);
		std::thread job([&] {
			jobThread = ::GetCurrentThreadId();
			while (!go) ::Sleep(0);
			{
				const EngineTrace::RunScope run;
				Spin(1.0);
				EngineTrace::EntryEnds(3, 1, 0x1111, 1, false);
				{
					// An entry that runs a list of its own keeps its beginning.
					const EngineTrace::RunScope inner;
					Spin(1.0);
					EngineTrace::EntryEnds(4, 1, 0x2222, 2, false);
				}
				::EnterCriticalSection(&section);
				holds = true;
				Spin(4.0);
				::LeaveCriticalSection(&section);
				EngineTrace::EntryEnds(3, 1, 0x3333, 1, false);
				EngineTrace::EntryEnds(3, 1, 0x4444, 1, true);
			}
			WaitHere(never, 3);  // between lists: no row
		});
		std::thread straggler;
		EngineTrace::Start({ .main = ::GetCurrentThreadId() });
		straggler = std::thread([&] {
			const EngineTrace::RunScope run;
			WaitHere(never, 60);  // still inside the wrapper when the recording and the swap end
			late = true;
		});
		EngineTrace::UpdateEnds(1);
		{
			const EngineTrace::Scope update(Part::Update);
			EngineTrace::ListBegins(3, 1, 3);
			go = true;
			while (!holds) {}
			{
				const EngineTrace::Scope inner(Part::JoinWait, nullptr, 2);
				::EnterCriticalSection(&section);  // held by the job for about 4 ms more
				::LeaveCriticalSection(&section);
			}
			{
				const EngineTrace::Scope tick(Part::Tick, "tick");
				::SetLastError(1234);
				WaitHere(never, 5);
				Check(::GetLastError() == 1234, "the last error passes through");
			}
			std::mutex mutex;  // a free lock is no wait
			for (int i = 0; i < 1000; ++i)
				const std::scoped_lock lock(mutex);
			for (const auto start = EngineTrace::Now(); Ms(EngineTrace::Now() - start) < 2.0;)
				::SwitchToThread();
		}
		EngineTrace::UpdateEnds(2);
		job.join();
		EngineTrace::Stop();
		ImportWaits::Restore();
		Check(!ImportWaits::In() && ImportWaits::LastReport().left == 0, "the imports are put back");
		const auto rows = EngineTrace::Take();
		Check(!late, "a thread is still inside its wait when the rows are taken");
		straggler.join();
		Check(late, "and comes out of it after them");

		Check(rows.updates.rows.size() == 2 && rows.updates.rows[1].snapshot == 2, "two update ends");
		Check(rows.spans.rows.size() == 3 && rows.spans.rows[0].part == Part::JoinWait && rows.spans.rows[0].argument == 2 && rows.spans.rows[2].part == Part::Update, "three parts, the inner first");
		Check(rows.entries.rows.size() == 3, "three entries, no marker");
		for (const auto& entry : rows.entries.rows) {
			const auto ms = Ms(entry.end - entry.start);
			if (entry.function == 0x1111 || entry.function == 0x2222)
				Check(ms >= 1.0 && ms < 3.0, "an entry's length");
			if (entry.function == 0x3333)
				Check(ms >= 4.9 && static_cast<double>(entry.cycles) / rows.cyclesPerTick >= 0.5 * static_cast<double>(entry.end - entry.start), "the entry around a nested list has its own beginning and its CPU time");
		}
		int lock = 0, wait = 0, spin = 0;
		for (std::size_t i = 0; i < rows.blocks.rows.size(); ++i) {
			const auto& row = rows.blocks.rows[i];
			const auto role = rows.threads[rows.blocks.threads[i]].role;
			const auto ms = Ms(row.end - row.start);
			HMODULE module = nullptr;
			::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(row.stack[0]), &module);
			if (role == Role::Main && row.call == Call::EnterCriticalSection)
				lock += row.part == Part::JoinWait && ms > 2.0 && module == ::GetModuleHandleW(nullptr) && row.frames > 2;
			if (role == Role::Main && row.call == Call::WaitForSingleObject)
				wait += row.part == Part::Tick && std::string_view(row.name) == "tick" && ms >= 4.0 && row.calls == 1;
			if (role == Role::Main && row.call == Call::SwitchToThread)
				spin += static_cast<int>(row.calls);
		}
		Check(lock == 1, "the held lock is one wait, in its part, with this program's stack");
		Check(wait == 1, "the timed wait is one row");
		Check(spin > 1, "a spin on SwitchToThread shows, its short calls together");
		Check(rows.blocks.dropped == 0 && rows.entries.dropped == 0, "nothing dropped");
		std::printf("%zu waits, %zu threads, %.0f ns a scope\n", rows.blocks.rows.size(), rows.threads.size(), [] {
			EngineTrace::Prepare(1.0f);
			EngineTrace::Start({ .main = ::GetCurrentThreadId() });
			const auto start = EngineTrace::Now();
			for (int i = 0; i < 10000; ++i)
				const EngineTrace::Scope scope(Part::Tick);
			const auto ns = Ms(EngineTrace::Now() - start) * 1e6 / 10000.0;
			EngineTrace::Stop();
			EngineTrace::Discard();
			return ns;
		}());
		::DeleteCriticalSection(&section);
		::CloseHandle(never);
	}

	/** @brief Short jobs in a row share one, and any number of jobs leaves the other rows their room. */
	void Jobs()
	{
		EngineTrace::Prepare(0.0f);
		EngineTrace::Start({ .main = ::GetCurrentThreadId() });
		const auto spin = [](double a_ms) { for (const auto start = EngineTrace::Now(); Ms(EngineTrace::Now() - start) < a_ms;) {} };
		{
			const EngineTrace::RunScope run;
			for (int i = 0; i < 1000; ++i)
				EngineTrace::EntryEnds(1, 1, 0x1111, 1, false);
			spin(1.0);
			EngineTrace::EntryEnds(1, 1, 0x1111, 1, false);
			EngineTrace::EntryEnds(1, 1, 0x1111, 1, false);
			EngineTrace::EntryEnds(1, 1, 0, 1, true);
			EngineTrace::EntryEnds(1, 2, 0x1111, 1, false);
		}
		EngineTrace::Stop();
		auto rows = EngineTrace::Take();
		std::uint32_t jobs = 0, alone = 0;
		for (const auto& entry : rows.entries.rows) {
			jobs += entry.jobs;
			if (Ms(entry.end - entry.start) >= 1.0 && entry.jobs == 1)
				++alone;
			Check(entry.round == 1 || entry.jobs == 1, "a row holds one round's jobs");
		}
		Check(jobs == 1003, "every job is counted");
		// The machine may take the thread away between two of them, which makes that one long.
		Check(rows.entries.rows.size() >= 4 && rows.entries.rows.size() < 200, "short jobs share rows");
		Check(alone >= 1, "a long one has its own");
		Check(rows.firstDrop == 0, "nothing dropped");

		EngineTrace::Prepare(0.0f);
		EngineTrace::Start({ .main = ::GetCurrentThreadId() });
		{
			const EngineTrace::RunScope run;
			for (std::uint64_t i = 0; i < 1'000'000; ++i)
				EngineTrace::EntryEnds(1, i, 0x1111, 1, false);
		}
		for (std::uint64_t i = 0; i < 1000; ++i)
			EngineTrace::ListBegins(1, i, 1);
		EngineTrace::Stop();
		rows = EngineTrace::Take();
		Check(rows.entries.dropped > 0 && rows.entries.rows.size() + rows.entries.dropped == 1'000'000, "jobs without room are counted");
		Check(rows.firstDrop > rows.start && rows.firstDrop <= rows.stop, "and when the first was");
		Check(rows.rounds.rows.size() == 1000 && rows.rounds.dropped == 0, "the other rows still have room");
	}

	/** @brief More rows than the pool holds: they are counted, and the next recording starts clean. */
	void Full()
	{
		EngineTrace::Prepare(0.0f);
		EngineTrace::Start({ .main = ::GetCurrentThreadId() });
		constexpr std::uint64_t kRows = 2'000'000;
		for (std::uint64_t i = 0; i < kRows; ++i)
			EngineTrace::ListBegins(1, i, 1);
		EngineTrace::Stop();
		auto rows = EngineTrace::Take();
		Check(rows.rounds.dropped > 0 && rows.rounds.rows.size() + rows.rounds.dropped == kRows, "rows without room are counted");
		bool ordered = true;
		for (std::size_t i = 0; i < rows.rounds.rows.size(); ++i)
			ordered = ordered && rows.rounds.rows[i].round == i;
		Check(ordered, "and those before them are kept in order");
		EngineTrace::Prepare(0.0f);
		EngineTrace::Start({ .main = ::GetCurrentThreadId() });
		EngineTrace::ListBegins(1, 5, 1);
		EngineTrace::Stop();
		rows = EngineTrace::Take();
		Check(rows.rounds.rows.size() == 1 && rows.rounds.dropped == 0, "the next recording holds only its own");
		EngineTrace::ListBegins(1, 6, 1);
		EngineTrace::Prepare(0.0f);
		EngineTrace::Discard();
		Check(EngineTrace::Take().rounds.rows.empty(), "a dropped recording leaves nothing");
	}
}

int main()
{
	Flattening();
	Chaining();
	Swapping();
	Recording();
	Jobs();
	Full();
	std::printf(failures ? "%d failed\n" : "all passed\n", failures);
	return failures != 0;
}
