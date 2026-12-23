// engine/: what the game's threads did and waited for in every update of the window. The recording is Scheduling/EngineTrace's and
// ImportWaits'; this file starts and ends it with the capture, and writes the rows and the summary.

#include "EngineNames.h"
#include "SectionsInternal.h"

#include "RenderGraph/Async/Lanes.h"
#include "Scheduling/EngineJobs.h"
#include "Scheduling/EngineTimeline.h"
#include "Scheduling/EngineTrace.h"
#include "Scheduling/ImportWaits.h"
#include "Simulation/Step.h"
#include "Utils/FrameTiming.h"
#include "Utils/Runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <numeric>
#include <tuple>
#include <unordered_map>

namespace Diagnostics::Sections
{
	namespace
	{
		namespace EngineTrace = Scheduling::EngineTrace;
		namespace EngineTimeline = Scheduling::EngineTimeline;
		namespace ImportWaits = Scheduling::ImportWaits;
		using EngineTrace::Part;
		using EngineTrace::Role;

		// ---- on and off. The memory and the imports are a worker's to change, and a capture can be cancelled and the next one begun before the
		// worker got to it. So a worker's job brings both to what is wanted when it runs, whichever capture asked for it.

		std::atomic<std::uint32_t> g_wanted{ 0 };    // the capture that wants them, 0: none
		std::atomic<std::uint32_t> g_prepared{ 0 };  // the capture they are ready for
		std::atomic<std::uint32_t> g_pending{ 0 };   // jobs on their way
		std::atomic<float> g_seconds{ 0.0f };
		std::mutex g_workers;  // workers only

		void Reconcile()
		{
			const std::scoped_lock lock(g_workers);
			const auto wanted = g_wanted.load(std::memory_order_acquire);
			if (wanted && g_prepared.load(std::memory_order_acquire) == wanted)
				return;
			ImportWaits::Restore();
			if (!wanted)
				return;
			EngineTrace::Prepare(g_seconds.load(std::memory_order_relaxed));
			ImportWaits::Swap([] { return g_wanted.load(std::memory_order_acquire) != 0; });
			// Cancelled meanwhile: the cancel's own job may have run before this one had the lock, or not. Either way the imports go back.
			if (g_wanted.load(std::memory_order_acquire) != wanted) {
				ImportWaits::Restore();
				EngineTrace::Discard();
				return;
			}
			g_prepared.store(wanted, std::memory_order_release);
		}

		// ---- names

		/** @brief Addresses as text: a module's file name and the offset, and the function's name where the table has it. One worker. */
		class Names
		{
		public:
			struct Place
			{
				std::string module;  // "?" for code in no module
				std::string text;
			};

			/** @brief A function by its address. */
			const Place& Function(std::uintptr_t a_address)
			{
				return Find(functions, a_address, [&](Place& a_out) {
					if (const auto known = table.find(a_address); known != table.end())
						a_out.text = known->second;
				});
			}

			/** @brief A place in a function's code. */
			const Place& Code(std::uintptr_t a_address)
			{
				return Find(code, a_address, [&](Place& a_out) {
					DWORD64 base = 0;
					const auto* entry = ::RtlLookupFunctionEntry(a_address, &base, nullptr);
					if (!entry)
						return;
					if (const auto known = table.find(base + entry->BeginAddress); known != table.end())
						a_out.text += fmt::format(" ({})", known->second);
				});
			}

		private:
			using Cache = std::unordered_map<std::uintptr_t, Place>;
			template <class F>
			const Place& Find(Cache& a_cache, std::uintptr_t a_address, F&& a_name)
			{
				const auto [it, added] = a_cache.try_emplace(a_address);
				if (added) {
					auto& place = it->second;
					HMODULE module = nullptr;
					if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_address), &module)) {
						std::wstring path(1024, L'\0');
						path.resize(::GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size())));
						// The file name alone: a path can hold the user's name.
						const auto file = std::filesystem::path(path).filename().u8string();
						place.module.assign(file.begin(), file.end());
						place.text = fmt::format("{}+{:x}", place.module, a_address - reinterpret_cast<std::uintptr_t>(module));
					} else {
						place.module = "?";
						place.text = "code in no module";
					}
					a_name(place);
				}
				return it->second;
			}

			const std::unordered_map<std::uintptr_t, const char*> table = EngineNames::Resolve();
			Cache functions, code;
		};

		/** @brief Whether a module's frames only pass a wait on: the C++ runtime's and Windows'. The code above them is what waits. */
		bool PassesOn(std::string_view a_module)
		{
			std::string name(a_module);
			std::ranges::transform(name, name.begin(), [](char a_char) { return a_char >= 'A' && a_char <= 'Z' ? static_cast<char>(a_char + 32) : a_char; });
			for (const auto* module : { "msvcp140", "vcruntime140", "concrt140", "ucrtbase", "kernelbase", "kernel32", "ntdll", "user32" })
				if (name.starts_with(module))
					return true;
			return false;
		}

		constexpr std::array kCallNames{ "WaitForSingleObject", "WaitForSingleObjectEx", "WaitForMultipleObjects", "WaitForMultipleObjectsEx", "SignalObjectAndWait",
			"MsgWaitForMultipleObjects", "MsgWaitForMultipleObjectsEx", "WaitMessage", "Sleep", "SleepEx", "SwitchToThread", "EnterCriticalSection", "AcquireSRWLockExclusive",
			"AcquireSRWLockShared", "SleepConditionVariableCS", "SleepConditionVariableSRW", "WaitOnAddress", "ReadFile", "WriteFile", "FlushFileBuffers" };
		static_assert(kCallNames.size() == static_cast<std::size_t>(EngineTrace::Call::kCount));

		constexpr std::array kPartNames{ "Main::Update", "engine call", "player", "join wait", "join work", "read window wait", "Havok wait", "frame-job wait", "UI job wait",
			"render thread park wait", "rate cap", "capture", "game frame", "game half", "engine frame", "tick callback" };
		static_assert(kPartNames.size() == static_cast<std::size_t>(Part::kCount));

		const char* RoleName(Role a_role)
		{
			switch (a_role) {
			case Role::Main:
				return "main";
			case Role::Render:
				return "render";
			case Role::Submit:
				return "submit";
			case Role::Job:
				return "job";
			default:
				return "?";
			}
		}

		// ---- the columns of an update's time, which add up to its interval

		constexpr std::size_t kReasons = EngineTrace::kJoinReasons.size();
		enum Column : std::size_t
		{
			kPlayer,
			kEngineCalls,
			kJoinWait,
			kJoinWork = kJoinWait + kReasons,
			kReadWindowWait = kJoinWork + kReasons,
			kHavokWait,
			kFrameJobWait,
			kUiJobWait,
			kParkWait,
			kRateCap,
			kCapture,
			kGameFrame,
			kGameHalf,
			kEngineFrame,
			kTick,
			// The unaccounted time: no part of CS's covers it. It is the engine's or another plugin's code, by where it lies.
			kAfterTick,       // Main::Update after the frame-job wait's callbacks, with the plugins' hooks at its end
			kBetweenUpdates,  // outside Main::Update: the message loop
			kBeforePass,      // Main::Update up to the pass's first call; all of it in a paused update
			kInPass,          // between the calls that have a part
			kColumns
		};
		constexpr std::array<const char*, kColumns> kColumnNames{ "player", "engine_calls", "join_wait_lane_pass", "join_wait_done", "join_wait_special", "join_wait_idle", "join_wait_other",
			"join_work_lane_pass", "join_work_done", "join_work_special", "join_work_idle", "join_work_other", "read_window_wait", "havok_wait", "frame_job_wait", "ui_job_wait", "park_wait",
			"rate_cap", "capture", "game_frame", "game_half", "engine_frame", "tick", "unaccounted_after_tick", "unaccounted_between_updates", "unaccounted_before_pass",
			"unaccounted_in_pass" };

		std::size_t ColumnOf(Part a_part, std::uint8_t a_argument)
		{
			const auto reason = std::min<std::size_t>(a_argument, kReasons - 1);
			switch (a_part) {
			case Part::Player:
				return kPlayer;
			case Part::EngineCall:
				return kEngineCalls;
			case Part::JoinWait:
				return kJoinWait + reason;
			case Part::JoinWork:
				return kJoinWork + reason;
			case Part::ReadWindowWait:
				return kReadWindowWait;
			case Part::HavokWait:
				return kHavokWait;
			case Part::FrameJobWait:
				return kFrameJobWait;
			case Part::UiJobWait:
				return kUiJobWait;
			case Part::ParkWait:
				return kParkWait;
			case Part::RateCap:
				return kRateCap;
			case Part::Capture:
				return kCapture;
			case Part::GameFrame:
				return kGameFrame;
			case Part::GameHalf:
				return kGameHalf;
			case Part::EngineFrame:
				return kEngineFrame;
			case Part::Tick:
				return kTick;
			default:
				return kInPass;
			}
		}

		struct Update
		{
			std::size_t cut = 0;  // its number: the update end it begins at
			std::int64_t from = 0, to = 0;
			std::uint64_t cycles = 0;
			std::array<std::int64_t, kColumns> parts{};
			std::uint64_t unaccountedCycles = 0;
			std::int64_t waits = 0, unaccountedWaits = 0;  // ImportWaits' rows on the main thread

			std::int64_t Unaccounted() const { return std::accumulate(parts.begin() + kAfterTick, parts.end(), std::int64_t{ 0 }); }
		};

		std::string Quoted(std::string_view a_text)
		{
			if (a_text.find_first_of(",\"\n") == std::string_view::npos)
				return std::string(a_text);
			std::string out = "\"";
			for (const auto c : a_text)
				out += c == '"' ? std::string("\"\"") : std::string(1, c);
			return out + '"';
		}

		/** @brief The files, from the rows. One worker. */
		class Report
		{
		public:
			Report(EngineTrace::Recording a_rows, ImportWaits::Report a_imports, std::int64_t a_zero) :
				rows(std::move(a_rows)), imports(std::move(a_imports)), zero(a_zero)
			{
				LARGE_INTEGER frequency;
				::QueryPerformanceFrequency(&frequency);
				perMs = static_cast<double>(frequency.QuadPart) / 1000.0;
				Sort(rows.spans, [](const auto& a_row) { return a_row.start; });
				Sort(rows.updates, [](const auto& a_row) { return a_row.at; });
				Sort(rows.rounds, [](const auto& a_row) { return a_row.at; });
				Sort(rows.entries, [](const auto& a_row) { return a_row.end; });
				Sort(rows.listWaits, [](const auto& a_row) { return a_row.start; });
				Sort(rows.blocks, [](const auto& a_row) { return a_row.start; });
				for (const auto& entry : rows.entries.rows)
					runs.push_back({ entry.start, std::max(entry.end, entry.start + 1) });
				MakeUpdates();
			}

			Capture::Files Files()
			{
				Capture::Files files;
				files.push_back({ "engine/summary.txt", Summary(), State() });
				files.push_back({ "engine/updates.csv", Updates() });
				files.push_back({ "engine/spans.csv", Spans() });
				files.push_back({ "engine/list-rounds.csv", Rounds() });
				files.push_back({ "engine/list-waits.csv", ListWaits() });
				files.push_back({ "engine/entries.csv", Entries() });
				files.push_back({ "engine/waits.csv", Waits() });
				files.push_back({ "engine/threads.csv", Threads() });
				// Last, since the entries gave the functions their numbers.
				files.push_back({ "engine/functions.csv", Functions() });
				return files;
			}

		private:
			template <class T, class F>
			static void Sort(EngineTrace::Rows<T>& a_rows, F&& a_key)
			{
				std::vector<std::size_t> order(a_rows.rows.size());
				std::iota(order.begin(), order.end(), std::size_t{ 0 });
				// Stable: of two parts with the same times the one written first is the inner one.
				std::ranges::stable_sort(order, {}, [&](std::size_t a_index) { return a_key(a_rows.rows[a_index]); });
				EngineTrace::Rows<T> sorted;
				sorted.dropped = a_rows.dropped;
				sorted.rows.reserve(order.size());
				sorted.threads.reserve(order.size());
				for (const auto index : order) {
					sorted.rows.push_back(a_rows.rows[index]);
					sorted.threads.push_back(a_rows.threads[index]);
				}
				a_rows = std::move(sorted);
			}

			double Ms(std::int64_t a_ticks) const { return static_cast<double>(a_ticks) / perMs; }
			double At(std::int64_t a_time) const { return a_time ? Ms(a_time - zero) : 0.0; }
			double CpuMs(std::uint64_t a_cycles) const { return rows.cyclesPerTick > 0.0 ? static_cast<double>(a_cycles) / rows.cyclesPerTick / perMs : 0.0; }
			Role RoleOf(std::uint8_t a_thread) const { return a_thread < rows.threads.size() ? rows.threads[a_thread].role : Role::None; }

			/** @brief The number of the update a time lies in, or nothing before the first. */
			std::string UpdateAt(std::int64_t a_time) const
			{
				const auto& ends = rows.updates.rows;
				const auto after = std::ranges::upper_bound(ends, a_time, {}, &EngineTrace::UpdateRow::at);
				return after == ends.begin() ? std::string{} : fmt::format("{}", after - ends.begin() - 1);
			}

			void MakeUpdates()
			{
				const auto& ends = rows.updates.rows;
				std::vector<EngineTimeline::Point> cuts;
				for (const auto& end : ends)
					cuts.push_back({ end.at, end.cycles });
				if (cuts.size() < 2)
					return;
				std::vector<EngineTimeline::Span> spans;
				// An update ends inside Main::Update. The recording's first and last calls of it have no row, since they began before or ended after it,
				// and their time cannot be told from the message loop's: those updates are left out.
				std::vector<bool> whole(cuts.size());
				for (const auto& span : rows.spans.rows) {
					spans.push_back({ { span.start, span.cyclesStart }, { span.end, span.cyclesEnd } });
					if (span.part == Part::Update)
						for (auto cut = std::ranges::lower_bound(cuts, span.start, {}, &EngineTimeline::Point::time); cut != cuts.end() && cut->time <= span.end; ++cut)
							whole[static_cast<std::size_t>(cut - cuts.begin())] = true;
				}
				// Without the overlapped tail nothing marks Main::Update, and all unaccounted time counts as outside it.
				marked = std::ranges::find(rows.spans.rows, Part::Update, &EngineTrace::SpanRow::part) != rows.spans.rows.end();
				if (!marked)
					whole.assign(whole.size(), true);
				std::vector<Update> all(cuts.size() - 1);
				for (std::size_t i = 0; i < all.size(); ++i) {
					all[i].cut = i;
					all[i].from = cuts[i].time;
					all[i].to = cuts[i + 1].time;
					all[i].cycles = cuts[i + 1].cycles - cuts[i].cycles;
				}
				// The unaccounted pieces, in the order of time, for the waits that lie in them.
				std::vector<std::pair<std::int64_t, std::int64_t>> open;
				EngineTimeline::Flatten(spans, cuts, [&](std::size_t a_interval, std::size_t a_span, const EngineTimeline::Point& a_start, const EngineTimeline::Point& a_end) {
					auto& update = all[a_interval];
					const auto length = a_end.time - a_start.time;
					const bool outside = a_span == EngineTimeline::kNone;
					if (!outside) {
						auto& own = self[a_span];
						own.first += length;
						own.second += a_end.cycles - a_start.cycles;
					}
					if (!outside && rows.spans.rows[a_span].part != Part::Update) {
						const auto& span = rows.spans.rows[a_span];
						update.parts[ColumnOf(span.part, span.argument)] += length;
						return;
					}
					update.unaccountedCycles += a_end.cycles - a_start.cycles;
					open.emplace_back(a_start.time, a_end.time);
					if (outside)
						update.parts[kBetweenUpdates] += length;
					else if (rows.spans.rows[a_span].start < update.from)
						update.parts[kAfterTick] += length;
					else {
						// The pass's beginning lies in the row of the update's end.
						const auto pass = ends[a_interval + 1].passStart;
						const auto before = pass ? EngineTimeline::Overlap(a_start.time, a_end.time, a_start.time, pass) : length;
						update.parts[kBeforePass] += before;
						update.parts[kInPass] += length - before;
					}
				});
				for (std::size_t i = 0; i < rows.blocks.rows.size(); ++i) {
					if (RoleOf(rows.blocks.threads[i]) != Role::Main)
						continue;
					const auto& wait = rows.blocks.rows[i];
					for (auto at = std::ranges::upper_bound(all, wait.start, {}, &Update::to); at != all.end() && at->from < wait.end; ++at) {
						at->waits += EngineTimeline::Overlap(wait.start, wait.end, at->from, at->to);
						for (auto piece = std::ranges::upper_bound(open, std::max(wait.start, at->from), {}, &std::pair<std::int64_t, std::int64_t>::second);
							piece != open.end() && piece->first < std::min(wait.end, at->to); ++piece)
							at->unaccountedWaits += EngineTimeline::Overlap(piece->first, piece->second, std::max(wait.start, at->from), std::min(wait.end, at->to));
					}
				}
				for (auto& update : all)
					if (whole[update.cut] && whole[update.cut + 1])
						updates.push_back(update);
					else
						++partial;
			}

			std::size_t FunctionId(std::uintptr_t a_function) { return functionIds.try_emplace(Scheduling::EngineJobs::EngineFunction(a_function), functionIds.size()).first->second; }
			const std::string& FunctionName(std::uintptr_t a_function) { return names.Function(Scheduling::EngineJobs::EngineFunction(a_function)).text; }

			/** @brief The first frame that is not the runtime's: whose wait it is. */
			const Names::Place& Owner(const EngineTrace::BlockRow& a_wait)
			{
				for (std::size_t i = 0; i < a_wait.frames; ++i)
					if (const auto& place = names.Code(a_wait.stack[i]); !PassesOn(place.module))
						return place;
				return names.Code(a_wait.stack[0]);
			}

			std::string State() const
			{
				const auto dropped = rows.spans.dropped + rows.updates.dropped + rows.rounds.dropped + rows.entries.dropped + rows.listWaits.dropped + rows.blocks.dropped;
				if (updates.empty())
					return "failed: no whole update in the window";
				return dropped ? fmt::format("incomplete: {} rows did not fit, the first {:.0f} ms into the window", dropped, At(rows.firstDrop)) : std::string("ok");
			}

			double UnseenMs(const Update& a_update) const
			{
				return std::max(0.0, Ms(a_update.Unaccounted() - a_update.unaccountedWaits) - CpuMs(a_update.unaccountedCycles));
			}

			std::string Updates()
			{
				std::string out = "update,snapshot,kind,start_ms,interval_ms,cpu_ms,pass_ms,outside_pass_ms";
				for (std::size_t i = 0; i < kAfterTick; ++i)
					fmt::format_to(std::back_inserter(out), ",{}_ms", kColumnNames[i]);
				out += ",unaccounted_ms";
				for (std::size_t i = kAfterTick; i < kColumns; ++i)
					fmt::format_to(std::back_inserter(out), ",{}_ms", kColumnNames[i]);
				out += ",unaccounted_cpu_ms,unaccounted_wait_ms,unseen_off_cpu_ms,import_wait_ms\n";
				for (const auto& update : updates) {
					const auto& end = rows.updates.rows[update.cut + 1];
					const auto interval = update.to - update.from;
					const auto pass = end.passStart ? end.passEnd - end.passStart : 0;
					fmt::format_to(std::back_inserter(out), "{},{},{},{:.3f},{:.4f},{:.4f},{:.4f},{:.4f}", update.cut, end.snapshot, !end.passStart ? "paused" : end.lane ? "lane" :
																																											"main-only",
						At(update.from), Ms(interval), CpuMs(update.cycles), Ms(pass), Ms(interval - pass));
					for (std::size_t i = 0; i < kAfterTick; ++i)
						fmt::format_to(std::back_inserter(out), ",{:.4f}", Ms(update.parts[i]));
					fmt::format_to(std::back_inserter(out), ",{:.4f}", Ms(update.Unaccounted()));
					for (std::size_t i = kAfterTick; i < kColumns; ++i)
						fmt::format_to(std::back_inserter(out), ",{:.4f}", Ms(update.parts[i]));
					fmt::format_to(std::back_inserter(out), ",{:.4f},{:.4f},{:.4f},{:.4f}\n", CpuMs(update.unaccountedCycles), Ms(update.unaccountedWaits), UnseenMs(update), Ms(update.waits));
				}
				return out;
			}

			std::string Spans()
			{
				std::string out = "update,part,name,start_ms,ms,self_ms,self_cpu_ms\n";
				for (std::size_t i = 0; i < rows.spans.rows.size(); ++i) {
					const auto& span = rows.spans.rows[i];
					const auto own = self.contains(i) ? self.at(i) : std::pair<std::int64_t, std::uint64_t>{};
					const bool join = span.part == Part::JoinWait || span.part == Part::JoinWork;
					fmt::format_to(std::back_inserter(out), "{},{},{},{:.3f},{:.4f},{:.4f},{:.4f}\n", UpdateAt(span.start), kPartNames[static_cast<std::size_t>(span.part)],
						Quoted(span.name                         ? span.name :
							   join                              ? EngineTrace::kJoinReasons[std::min<std::size_t>(span.argument, kReasons - 1)] :
							   span.part == Part::ReadWindowWait ? EngineTrace::kReadWindows[std::min<std::size_t>(span.argument, EngineTrace::kReadWindows.size() - 1)] :
																   ""),
						At(span.start), Ms(span.end - span.start), Ms(own.first), CpuMs(own.second));
				}
				return out;
			}

			std::string Rounds()
			{
				struct Seen
				{
					std::int64_t first = 0, last = 0, work = 0;
					std::uint32_t ran = 0;
					std::uintptr_t function = 0;
				};
				std::map<std::pair<std::uint32_t, std::uint64_t>, Seen> seen;
				for (const auto& entry : rows.entries.rows) {
					auto& round = seen[{ entry.list, entry.round }];
					round.first = round.ran ? std::min(round.first, entry.start) : entry.start;
					round.ran += entry.jobs;
					round.last = entry.end;  // the rows are sorted by it
					round.function = entry.function;
					round.work += entry.end - entry.start;
				}
				std::string out = "update,list,round,begin_ms,first_start_ms,end_ms,jobs,entries_with_markers,work_ms,last_job\n";
				for (const auto& round : rows.rounds.rows) {
					const auto it = seen.find({ round.list, round.round });
					const auto found = it == seen.end() ? Seen{} : it->second;
					fmt::format_to(std::back_inserter(out), "{},{},{},{:.3f},", UpdateAt(round.at), Quoted(Scheduling::EngineJobs::ListName(round.list)), round.round, At(round.at));
					if (found.ran)
						fmt::format_to(std::back_inserter(out), "{:.3f},{:.3f},{},{},{:.4f},{}\n", At(found.first), At(found.last), found.ran, round.entries, Ms(found.work), Quoted(FunctionName(found.function)));
					else
						fmt::format_to(std::back_inserter(out), ",,0,{},0,\n", round.entries);
				}
				return out;
			}

			std::string ListWaits()
			{
				// The last entry of a round to end before the wait did.
				std::map<std::pair<std::uint32_t, std::uint64_t>, std::vector<std::size_t>> byRound;
				for (std::size_t i = 0; i < rows.entries.rows.size(); ++i)
					byRound[{ rows.entries.rows[i].list, rows.entries.rows[i].round }].push_back(i);
				std::string out = "update,thread,list,round,start_ms,ms,blocked_ms,helped,last_job,last_job_ms,last_job_end_ms,last_job_thread\n";
				for (std::size_t i = 0; i < rows.listWaits.rows.size(); ++i) {
					const auto& wait = rows.listWaits.rows[i];
					fmt::format_to(std::back_inserter(out), "{},{},{},{},{:.3f},{:.4f},{:.4f},{}", UpdateAt(wait.start), rows.listWaits.threads[i],
						Quoted(Scheduling::EngineJobs::ListName(wait.list)), wait.round, At(wait.start), Ms(wait.end - wait.start), Ms(wait.blocked), wait.helps ? 1 : 0);
					const EngineTrace::EntryRow* last = nullptr;
					std::uint8_t thread = 0;
					if (const auto it = byRound.find({ wait.list, wait.round }); it != byRound.end())
						for (const auto index : it->second)
							if (rows.entries.rows[index].end <= wait.end) {
								last = &rows.entries.rows[index];
								thread = rows.entries.threads[index];
							}
					if (last)
						fmt::format_to(std::back_inserter(out), ",{},{:.4f},{:.3f},{}\n", Quoted(FunctionName(last->function)), Ms(last->end - last->start), At(last->end), thread);
					else
						out += ",,,,\n";
				}
				return out;
			}

			std::string Entries()
			{
				std::string out = "update,list,round,function,thread,start_ms,ms,cpu_ms,depth,jobs,longest_ms\n";
				out.reserve(rows.entries.rows.size() * 56);
				std::unordered_map<std::uint32_t, std::string> lists;
				for (std::size_t i = 0; i < rows.entries.rows.size(); ++i) {
					const auto& entry = rows.entries.rows[i];
					auto& list = lists[entry.list];
					if (list.empty())
						list = Quoted(Scheduling::EngineJobs::ListName(entry.list));
					fmt::format_to(std::back_inserter(out), "{},{},{},{},{},{:.3f},{:.4f},{:.4f},{},{},{:.4f}\n", UpdateAt(entry.start), list, entry.round, FunctionId(entry.function), rows.entries.threads[i],
						At(entry.start), Ms(entry.end - entry.start), CpuMs(entry.cycles), entry.depth, entry.jobs, Ms(entry.longest));
				}
				return out;
			}

			std::string Functions()
			{
				std::vector<std::uintptr_t> order(functionIds.size());
				for (const auto& [function, id] : functionIds)
					order[id] = function;
				std::string out = "function,name,module\n";
				for (std::size_t i = 0; i < order.size(); ++i) {
					const auto& place = names.Function(order[i]);
					fmt::format_to(std::back_inserter(out), "{},{},{}\n", i, Quoted(place.text), Quoted(place.module));
				}
				return out;
			}

			std::string Waits()
			{
				std::string out = "update,thread,role,start_ms,ms,calls,call,part,name,owner,stack\n";
				for (std::size_t i = 0; i < rows.blocks.rows.size(); ++i) {
					const auto& wait = rows.blocks.rows[i];
					std::string stack;
					for (std::size_t n = 0; n < wait.frames; ++n)
						stack += (n ? " < " : "") + names.Code(wait.stack[n]).text;
					fmt::format_to(std::back_inserter(out), "{},{},{},{:.3f},{:.4f},{},{},{},{},{},{}\n", UpdateAt(wait.start), rows.blocks.threads[i], RoleName(RoleOf(rows.blocks.threads[i])),
						At(wait.start), Ms(wait.end - wait.start), wait.calls, kCallNames[static_cast<std::size_t>(wait.call)], wait.part < Part::kCount ? kPartNames[static_cast<std::size_t>(wait.part)] : "",
						Quoted(wait.name ? wait.name : ""), Quoted(Owner(wait).module), Quoted(stack));
				}
				return out;
			}

			std::string Threads()
			{
				std::string out = "thread,role,id\n";
				for (std::size_t i = 0; i < rows.threads.size(); ++i)
					fmt::format_to(std::back_inserter(out), "{},{},{}\n", i, RoleName(rows.threads[i].role), rows.threads[i].id);
				return out;
			}

			/** @brief What a stretch of waiting for the job threads was spent on, by the chain of the entries that ended last. */
			void AddChain(std::map<std::string, std::int64_t>& a_to, std::int64_t a_from, std::int64_t a_end)
			{
				EngineTimeline::Chain(runs, a_from, a_end, [&](std::size_t a_run, std::int64_t a_length) {
					a_to[a_run == EngineTimeline::kWakeUp  ? "(after the last job: its marker, the wake-up)" :
						 a_run == EngineTimeline::kBetween ? "(no job running: sync points, starts)" :
															 FunctionName(rows.entries.rows[a_run].function)] += a_length;
				});
			}

			static bool OnJobs(Part a_part) { return a_part == Part::JoinWait || a_part == Part::FrameJobWait || a_part == Part::UiJobWait || a_part == Part::ReadWindowWait || a_part == Part::HavokWait; }

			template <class T>
			static std::vector<std::pair<std::string, T>> Largest(const std::map<std::string, T>& a_from, std::size_t a_most)
			{
				std::vector<std::pair<std::string, T>> out(a_from.begin(), a_from.end());
				std::ranges::stable_sort(out, std::greater{}, [](const auto& a_pair) { return a_pair.second; });
				if (out.size() > a_most)
					out.resize(a_most);
				return out;
			}

			void Describe(std::string& a_out, std::string_view a_title, const Update& a_update)
			{
				auto to = std::back_inserter(a_out);
				const auto interval = Ms(a_update.to - a_update.from);
				fmt::format_to(to, "\n{}: update {}, {:.2f} ms ({:.2f} on a CPU), {:.1f} ms into the window\n", a_title, a_update.cut, interval, CpuMs(a_update.cycles), At(a_update.from));
				std::map<std::string, std::int64_t> parts;
				for (std::size_t i = 0; i < kColumns; ++i)
					if (Ms(a_update.parts[i]) >= 0.05)
						parts[kColumnNames[i]] = a_update.parts[i];
				for (const auto& [name, ticks] : Largest(parts, 12))
					fmt::format_to(to, "  {:<30}{:8.2f} ms {:5.1f}%\n", name, Ms(ticks), 100.0 * Ms(ticks) / interval);
				if (const auto unseen = UnseenMs(a_update); unseen >= 0.05)
					fmt::format_to(to, "  of the unaccounted time {:.2f} ms was off the CPU with no wait seen\n", unseen);
				std::map<std::string, std::int64_t> held;
				for (const auto& span : rows.spans.rows)
					if (OnJobs(span.part) && span.start < a_update.to && span.end > a_update.from)
						AddChain(held, std::max(span.start, a_update.from), std::min(span.end, a_update.to));
				if (!held.empty())
					a_out += "  its waits for jobs were held by\n";
				for (const auto& [name, ticks] : Largest(held, 5))
					fmt::format_to(to, "    {:<48}{:8.2f} ms\n", name, Ms(ticks));
				std::map<std::string, std::int64_t> waits;
				for (std::size_t i = 0; i < rows.blocks.rows.size(); ++i)
					if (const auto& wait = rows.blocks.rows[i]; RoleOf(rows.blocks.threads[i]) == Role::Main && BesideColumns(wait) && wait.start < a_update.to && wait.end > a_update.from)
						waits[fmt::format("{} in {}", kCallNames[static_cast<std::size_t>(wait.call)], Owner(wait).text)] += EngineTimeline::Overlap(wait.start, wait.end, a_update.from, a_update.to);
				if (!waits.empty())
					a_out += "  waits on the main thread beside the columns that are waits\n";
				for (const auto& [name, ticks] : Largest(waits, 5))
					fmt::format_to(to, "    {:<64}{:8.2f} ms\n", name, Ms(ticks));
			}

			/** @brief Whether a main thread's wait is not a column of its own already. */
			static bool BesideColumns(const EngineTrace::BlockRow& a_wait)
			{
				return !OnJobs(a_wait.part) && a_wait.part != Part::RateCap && a_wait.part != Part::ParkWait;
			}

			std::string Summary()
			{
				std::string out = "What the game's updates took and waited for. docs/development/diagnostic-capture.md explains the columns.\n";
				auto to = std::back_inserter(out);
				if (updates.empty()) {
					fmt::format_to(to, "\nNo whole update in the window ({} update ends seen).\n", rows.updates.rows.size());
					return out;
				}
				std::vector<const Update*> order;
				for (const auto& update : updates)
					order.push_back(&update);
				std::ranges::stable_sort(order, {}, [](const Update* a_update) { return a_update->to - a_update->from; });
				const auto at = [&](double a_share) -> const Update& { return *order[EngineTimeline::Rank(order.size(), a_share)]; };
				const auto length = [&](const Update& a_update) { return Ms(a_update.to - a_update.from); };
				std::size_t lane = 0, paused = 0;
				double pass = 0.0, whole = 0.0;
				for (const auto& update : updates) {
					const auto& end = rows.updates.rows[update.cut + 1];
					lane += end.lane;
					paused += !end.passStart;
					pass += end.passStart ? Ms(end.passEnd - end.passStart) : 0.0;
					whole += length(update);
				}
				const auto count = static_cast<double>(updates.size());
				fmt::format_to(to, "\n{} updates ({} lane, {} main-only, {} paused; {} at the window's edges left out)\n", updates.size(), lane, updates.size() - lane - paused, paused, partial);
				fmt::format_to(to, "interval: mean {:.2f}, median {:.2f}, p95 {:.2f}, longest {:.2f} ms\n", whole / count, length(at(0.5)), length(at(0.95)), length(*order.back()));
				fmt::format_to(to, "in the pass (what the log's \"lane pass\" times) {:.2f} ms, outside it {:.2f} ms\n", pass / count, (whole - pass) / count);

				if (!marked)
					out += "Main::Update itself was not seen, so unaccounted_between_updates holds its unaccounted time too\n";

				Describe(out, "Median", at(0.5));
				Describe(out, "p95", at(0.95));
				Describe(out, "Longest", *order.back());

				// The slowest tenth against the rest shows which part makes an update long.
				const auto slow = std::max<std::size_t>(1, order.size() / 10);
				fmt::format_to(to, "\nms per update                       mean  median     p95 longest | slowest {:>3}  others\n", slow);
				const auto line = [&](std::string_view a_name, const std::function<double(const Update&)>& a_value) {
					std::vector<double> values;
					double sum = 0.0, slowSum = 0.0;
					for (std::size_t i = 0; i < order.size(); ++i) {
						values.push_back(a_value(*order[i]));
						sum += values.back();
						if (i + slow >= order.size())
							slowSum += values.back();
					}
					std::ranges::sort(values);
					if (values.back() < 0.01)
						return;
					const auto others = order.size() - slow;
					fmt::format_to(to, "{:<32}{:8.2f}{:8.2f}{:8.2f}{:8.2f} |{:12.2f}{:8.2f}\n", a_name, sum / count, values[EngineTimeline::Rank(values.size(), 0.5)],
						values[EngineTimeline::Rank(values.size(), 0.95)], values.back(), slowSum / static_cast<double>(slow), others ? (sum - slowSum) / static_cast<double>(others) : 0.0);
				};
				line("interval", length);
				line("on a CPU", [&](const Update& a_update) { return CpuMs(a_update.cycles); });
				for (std::size_t i = 0; i < kColumns; ++i)
					line(kColumnNames[i], [&](const Update& a_update) { return Ms(a_update.parts[i]); });
				line("unaccounted, all", [&](const Update& a_update) { return Ms(a_update.Unaccounted()); });
				line("  of it on a CPU", [&](const Update& a_update) { return CpuMs(a_update.unaccountedCycles); });
				line("  of it in waits.csv", [&](const Update& a_update) { return Ms(a_update.unaccountedWaits); });
				line("  of it off the CPU, unseen", [&](const Update& a_update) { return UnseenMs(a_update); });

				std::map<std::string, std::int64_t> held;
				for (const auto& span : rows.spans.rows)
					if (OnJobs(span.part))
						AddChain(held, span.start, span.end);
				out += "\nWhat the main thread's waits for jobs were held by, ms per update (the job that ended last, then the one before it, and so on)\n";
				for (const auto& [name, ticks] : Largest(held, 12))
					fmt::format_to(to, "  {:<48}{:8.3f}\n", name, Ms(ticks) / count);

				Waiters(out, "\nWaits on the main thread, beside the columns that are waits", Role::Main, count);
				Waiters(out, "\nWaits inside the jobs", Role::Job, count);
				Waiters(out, "\nThe render thread's waits", Role::Render, count);

				fmt::format_to(to, "\nImports replaced: {} in {} modules, in {:.1f} ms, put back in {:.1f} ms; {} not written, {} kept by a later hook\n", imports.imports, imports.modules, imports.swapMs,
					imports.restoreMs, imports.failed, imports.left);
				if (!imports.foreign.empty())
					out += "Imports another hook held, whose waits are not seen:\n";
				for (const auto& foreign : imports.foreign)
					fmt::format_to(to, "  {}\n", foreign);
				fmt::format_to(to, "Rows left out for room: {} parts, {} updates, {} rounds, {} entries, {} list waits, {} waits\n", rows.spans.dropped, rows.updates.dropped, rows.rounds.dropped,
					rows.entries.dropped, rows.listWaits.dropped, rows.blocks.dropped);
				return out;
			}

			void Waiters(std::string& a_out, std::string_view a_title, Role a_role, double a_updates)
			{
				struct Sum
				{
					std::int64_t ticks = 0, longest = 0;
					std::uint64_t count = 0;
					auto operator<=>(const Sum&) const = default;
				};
				std::map<std::string, Sum> sums;
				for (std::size_t i = 0; i < rows.blocks.rows.size(); ++i) {
					const auto& wait = rows.blocks.rows[i];
					if (RoleOf(rows.blocks.threads[i]) != a_role || (a_role == Role::Main && !BesideColumns(wait)))
						continue;
					auto& sum = sums[fmt::format("{} in {}", kCallNames[static_cast<std::size_t>(wait.call)], Owner(wait).text)];
					sum.ticks += wait.end - wait.start;
					sum.longest = std::max(sum.longest, wait.end - wait.start);
					++sum.count;
				}
				fmt::format_to(std::back_inserter(a_out), "{}: ms per update, waits per update, longest\n", a_title);
				if (sums.empty())
					fmt::format_to(std::back_inserter(a_out), "  none over {} us\n", EngineTrace::kLeastWaitUs);
				for (const auto& [name, sum] : Largest(sums, 10))
					fmt::format_to(std::back_inserter(a_out), "  {:<64}{:8.3f}{:8.2f}{:8.2f} ms\n", name, Ms(sum.ticks) / a_updates, static_cast<double>(sum.count) / a_updates, Ms(sum.longest));
			}

			EngineTrace::Recording rows;
			const ImportWaits::Report imports;
			const std::int64_t zero;  // the window's start
			double perMs = 1.0;
			std::vector<EngineTimeline::Run> runs;  // the entries, in the same order
			std::vector<Update> updates;            // the whole ones
			std::size_t partial = 0;
			bool marked = false;                                                           // Main::Update has rows
			std::unordered_map<std::size_t, std::pair<std::int64_t, std::uint64_t>> self;  // a part's time and cycles without the parts in it
			std::unordered_map<std::uintptr_t, std::size_t> functionIds;
			Names names;
		};

		class EngineWaits final : public Capture::Contributor
		{
		public:
			std::string Unavailable() const override
			{
				if (!Util::Runtime::In(Util::Runtime::kSeAe))
					return "only on " + Util::Runtime::Names(Util::Runtime::kSeAe);
				if (!Scheduling::EngineJobs::Installed())
					return "the job list hooks are not installed";
				if (Simulation::Running() != Simulation::Variant::Lane)
					return "the simulation lane does not run";
				return {};
			}
			void Begin(Capture::Context& a_context) override
			{
				id = ++captures;
				started = false;
				folder = a_context.Hold();
				g_seconds.store(a_context.Seconds(), std::memory_order_relaxed);
				g_wanted.store(id, std::memory_order_release);
				a_context.RunOn(Capture::Thread::Worker, "engine", [](Capture::Answer&) { Reconcile(); });
			}
			void Sample(Capture::Context&) override
			{
				if (started || g_prepared.load(std::memory_order_acquire) != id)
					return;
				started = true;
				EngineTrace::Start({
					.main = FrameTiming::ThreadId(FrameTiming::Thread::Main),
					.render = ::GetCurrentThreadId(),
					.submit = FrameTiming::ThreadId(FrameTiming::Thread::Submit),
				});
			}
			void End(Capture::Context& a_context) override
			{
				EngineTrace::Stop();
				g_wanted.store(0, std::memory_order_release);
				a_context.RunOn(Capture::Thread::Worker, "engine", [](Capture::Answer&) { Reconcile(); });
				// The job holds the folder itself.
				folder.reset();
			}
			void Cancel() override
			{
				EngineTrace::Stop();
				g_wanted.store(0, std::memory_order_release);
				// The folder is held until the imports are back.
				g_pending.fetch_add(1, std::memory_order_acq_rel);
				if (!RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "capture: engine trace off", [held = std::exchange(folder, nullptr)] {
						Reconcile();
						Drop();
						g_pending.fetch_sub(1, std::memory_order_acq_rel);
					}))
					g_pending.fetch_sub(1, std::memory_order_acq_rel);
			}
			bool Armed() const override
			{
				return EngineTrace::On() || (ImportWaits::In() && !g_pending.load(std::memory_order_acquire));
			}
			void Write(Capture::Writer& a_writer) override
			{
				if (!started) {
					a_writer.Note("engine", "failed: the recording was not ready when the window began");
					return;
				}
				EngineTrace::Recording rows;
				{
					const std::scoped_lock lock(g_workers);
					// A cancel gave the rows up, or the next capture has taken their place.
					if (g_prepared.load(std::memory_order_acquire) != id)
						return;
					rows = EngineTrace::Take();
					g_prepared.store(0, std::memory_order_release);
				}
				Capture::WriteFiles(a_writer, Report(std::move(rows), ImportWaits::LastReport(), a_writer.Start().qpc).Files());
			}

		private:
			/** @brief Gives a cancelled capture's rows up, unless the next capture prepared its own. */
			static void Drop()
			{
				const std::scoped_lock lock(g_workers);
				if (g_wanted.load(std::memory_order_acquire) || !g_prepared.exchange(0, std::memory_order_acq_rel))
					return;
				EngineTrace::Discard();
			}

			std::uint32_t captures = 0, id = 0;
			bool started = false;
			std::shared_ptr<const void> folder;
		};
	}

	void RegisterEngineWaits()
	{
		// Last of the stage: the sections before it hold the window's start for seconds, and the imports need not be swapped meanwhile.
		Capture::Register({ .name = "engine", .stage = Capture::Stage::Contents, .maxBytes = 128ull << 20, .deadline = std::chrono::milliseconds(15000), .order = 100 }, std::make_unique<EngineWaits>());
	}
}
