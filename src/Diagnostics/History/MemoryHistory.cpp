#include "Diagnostics/History/MemoryHistory.h"

#include "Snapshot/EngineReads.h"
#include "Utils/Clocks.h"

#include <BasicTelemetry/ProcessMemory.h>

#include <Render/Capture/RunRing.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <vector>

namespace Diagnostics::History::Memory
{
	namespace
	{
		constexpr std::size_t kRows = 720;
		constexpr std::int64_t kSecond = 1'000'000'000;
		constexpr std::int64_t kFirstStep = 5 * kSecond;
		constexpr std::int64_t kLogEvery = 600 * kSecond;

		struct Mark
		{
			std::int64_t at = 0;
			bool loaded = false;  // a load ended
			std::array<char, 80> what{};
		};

		struct Row
		{
			std::int64_t at = 0;
			std::uint32_t loads = 0;  // that ended before it
			std::uint32_t privateMB = 0, peakMB = 0, workingSetMB = 0, vramMB = 0, sharedGpuMB = 0, ramFreeMB = 0, commitFreeMB = 0;
			std::array<char, 80> what{};  // empty for a plain row
		};

		org::capture::LastValues<Mark, 64>& Marks()
		{
			// Never destroyed: the game thread may still use it while the process ends.
			static auto* const marks = new org::capture::LastValues<Mark, 64>();
			return *marks;
		}

		// The watchdog's thread replaces the whole list. Readers keep the one they took.
		std::atomic<std::shared_ptr<const std::vector<Row>>> g_rows;

		Row Read(std::int64_t a_at)
		{
			using namespace basic_telemetry::process_memory;
			constexpr auto mb = [](std::uint64_t a_bytes) { return static_cast<std::uint32_t>(a_bytes >> 20); };
			const auto process = ReadProcess();
			const auto system = ReadSystem();
			const auto gpu = ReadGpu();
			return { .at = a_at, .privateMB = mb(process.privateBytes), .peakMB = mb(process.peakPagefileUsage), .workingSetMB = mb(process.workingSet), .vramMB = mb(gpu.localUsage), .sharedGpuMB = mb(gpu.nonLocalUsage), .ramFreeMB = mb(system.ramAvailable), .commitFreeMB = mb(system.commitAvailable) };
		}

		std::string Describe(const Row& a_row, const std::string& a_change = {})
		{
			return fmt::format("the game holds {} MiB{}, at most {} so far, {} in RAM; video memory {} MiB and {} in system memory; free: {} MiB of RAM, {} with the page file",
				a_row.privateMB, a_change, a_row.peakMB, a_row.workingSetMB, a_row.vramMB, a_row.sharedGpuMB, a_row.ramFreeMB, a_row.commitFreeMB);
		}

		/** @brief The rows' one writer: the watchdog's thread. */
		class Keeper
		{
		public:
			void Tick()
			{
				WarnWhenLow();
				const auto now = Util::ClockNs();
				std::vector<Mark> marks;
				std::uint64_t lost = 0;
				for (const auto& mark : Marks().Read(lost))
					if (mark.at > taken)
						marks.push_back(mark);
				if (marks.empty() && now < nextRow)
					return;
				nextRow = now + step;
				auto row = Read(now);
				// A row for each, so that none hides another.
				for (const auto& mark : marks) {
					taken = mark.at;
					loads += mark.loaded;
					row.loads = loads;
					row.what = mark.what;
					if (mark.loaded)
						Log(row, fmt::format("load {} ended ({})", loads, mark.what.data()));
					Add(row);
				}
				row.loads = loads;
				if (now >= logged + kLogEvery)
					Log(row, "now");
				if (marks.empty())
					Add(row);
			}

		private:
			/** @brief Logs each time the memory Windows can still promise falls past a step. */
			void WarnWhenLow()
			{
				constexpr std::array<std::uint64_t, 5> kSteps{ 8ull << 30, 4ull << 30, 2ull << 30, 1ull << 30, 512ull << 20 };
				const auto system = basic_telemetry::process_memory::ReadSystem();
				std::size_t passed = 0;
				while (system.valid && passed < kSteps.size() && system.commitAvailable < kSteps[passed])
					++passed;
				if (passed > lowest) {
					lowest = passed;
					logger::warn("[Memory] Windows is running out: {}", Now());
				}
			}

			void Log(const Row& a_row, const std::string& a_when)
			{
				const auto change = before.at ? fmt::format(" ({:+} since the last of these lines)", static_cast<std::int64_t>(a_row.privateMB) - before.privateMB) : std::string{};
				logger::info("[Memory] {}: {}", a_when, Describe(a_row, change));
				before = a_row;
				logged = a_row.at;
			}

			void Add(const Row& a_row)
			{
				rows.push_back(a_row);
				if (rows.size() >= kRows) {
					// Loads thin out only when they fill the list by themselves.
					bool keep = false;
					const auto thin = [&](const Row& a_kept) { return !a_kept.what[0] && (keep = !keep); };
					if (!std::erase_if(rows, thin))
						std::erase_if(rows, [&](const Row&) { return (keep = !keep); });
					step *= 2;
				}
				g_rows.store(std::make_shared<const std::vector<Row>>(rows), std::memory_order_release);
			}

			std::vector<Row> rows;
			std::int64_t taken = 0, nextRow = 0, logged = Util::ClockNs(), step = kFirstStep;
			std::uint32_t loads = 0;
			std::size_t lowest = 0;  // WarnWhenLow's steps already logged
			Row before;
		};
	}

	void NoteMenu(std::string_view a_menu, bool a_opening)
	{
		Mark mark{ .at = Util::ClockNs(), .loaded = !a_opening && a_menu == RE::LoadingMenu::MENU_NAME };
		std::string what = fmt::format("{} {}", a_menu, a_opening ? "opened" : "closed");
		if (mark.loaded)
			if (const auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton()))
				if (const auto* cell = player->GetParentCell()) {
					const char* name = cell->GetFormEditorID();
					what = name && *name ? name : cell->IsExteriorCell() ? "exterior" :
					                                                       "interior";
				}
		what.copy(mark.what.data(), mark.what.size() - 1);
		Marks().Push(mark);
	}

	void Tick()
	{
		static Keeper keeper;
		keeper.Tick();
	}

	std::string Now() { return Describe(Read(Util::ClockNs())); }

	std::string Csv(std::int64_t a_now)
	{
		std::string out = "seconds,loads,private_mb,private_peak_mb,working_set_mb,vram_mb,shared_gpu_mb,ram_free_mb,commit_free_mb,event\n";
		if (const auto rows = g_rows.load(std::memory_order_acquire))
			for (const auto& row : *rows) {
				std::string what = row.what.data();
				std::ranges::replace(what, ',', ' ');
				out += fmt::format("{:.1f},{},{},{},{},{},{},{},{},{}\n", static_cast<double>(row.at - a_now) * 1e-9, row.loads, row.privateMB, row.peakMB, row.workingSetMB, row.vramMB,
					row.sharedGpuMB, row.ramFreeMB, row.commitFreeMB, what);
			}
		return out;
	}
}
