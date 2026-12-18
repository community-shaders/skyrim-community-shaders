#pragma once

#if !defined(CS_RELEASE_PROFILE)

#include "Snapshot/EngineReads.h"
#include "Utils/Switches.h"
#include <BasicTelemetry/ProcessMemory.h>

#include <Windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

/**
 * @brief One memory measure for A/B runs of different builds, native D3D11 or DXVK alike.
 *
 * It asks the kernel, so what it reads does not depend on the API or on either build's own accounting. CS_AB_PROBE=1 writes
 * CS-AB-memory.csv beside the log: a row a second, and a row at each Mark. Private bytes are the commit charge, which counts driver
 * regions that are not in RAM; the working set (and its peak) is what is in RAM. Tools: tools/cs-test/compare.py. The same file is in both builds.
 */
namespace MemProbe
{
	struct Reading
	{
		std::uint64_t localUsage = 0, localBudget = 0, nonLocalUsage = 0;
		std::uint64_t privateBytes = 0, workingSet = 0, peakWorkingSet = 0;
	};

	namespace detail
	{
		inline FILE*& File()
		{
			static FILE* file = nullptr;
			return file;
		}
		inline std::mutex& Lock()
		{
			static std::mutex lock;
			return lock;
		}
	}

	/** @brief This process' use of the adapter it uses most, and its own memory. */
	inline Reading Read()
	{
		Reading reading;
		const auto gpu = basic_telemetry::process_memory::ReadGpu();
		reading.localUsage = gpu.localUsage;
		reading.localBudget = gpu.localBudget;
		reading.nonLocalUsage = gpu.nonLocalUsage;
		const auto process = basic_telemetry::process_memory::ReadProcess();
		reading.privateBytes = process.privateBytes;
		reading.workingSet = process.workingSet;
		reading.peakWorkingSet = process.peakWorkingSet;
		return reading;
	}

	inline void Row(std::string_view a_label, std::uint32_t a_frame = 0)
	{
		const auto reading = Read();
		const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
		std::lock_guard guard(detail::Lock());
		if (auto* file = detail::File()) {
			std::fprintf(file, "%lld,%u,%.*s,%llu,%llu,%llu,%llu,%llu,%llu\n", static_cast<long long>(now), a_frame, static_cast<int>(a_label.size()), a_label.data(),
				static_cast<unsigned long long>(reading.localUsage >> 20), static_cast<unsigned long long>(reading.localBudget >> 20),
				static_cast<unsigned long long>(reading.nonLocalUsage >> 20), static_cast<unsigned long long>(reading.privateBytes >> 20),
				static_cast<unsigned long long>(reading.workingSet >> 20), static_cast<unsigned long long>(reading.peakWorkingSet >> 20));
			std::fflush(file);
		}
	}

	/** @brief Opens the file and starts the once-a-second rows, if CS_AB_PROBE=1. Any thread, once is enough. */
	inline void Start(const std::filesystem::path& a_directory)
	{
		static std::once_flag once;
		std::call_once(once, [&] {
			if (!Switches::On("CS_AB_PROBE"))
				return;
			{
				std::lock_guard guard(detail::Lock());
				detail::File() = _wfopen((a_directory / L"CS-AB-memory.csv").c_str(), L"w");
				if (auto* file = detail::File())
					std::fputs("epochMs,frame,label,localMiB,budgetMiB,nonLocalMiB,privateMiB,workingSetMiB,peakWorkingSetMiB\n", file);
			}
			std::thread([] {
				SetThreadDescription(GetCurrentThread(), L"CS memory probe");
				for (;;) {
					Row("");
					std::this_thread::sleep_for(std::chrono::seconds(1));
				}
			}).detach();
		});
	}

	/** @brief A named row, with where the player is. Any thread that may read the player. */
	inline void Mark(std::string_view a_label, std::uint32_t a_frame)
	{
		std::string label(a_label);
		if (auto* player = CS_ENGINE_READ(Player, RecordTime, RE::PlayerCharacter::GetSingleton())) {
			const auto position = player->GetPosition();
			const auto* cell = player->GetParentCell();
			const char* name = cell ? cell->GetFormEditorID() : nullptr;
			label += std::format(" @{:.0f}/{:.0f} {}", position.x, position.y, name && *name ? name : (cell && cell->IsExteriorCell() ? "exterior" : "?"));
			std::replace(label.begin(), label.end(), ',', ' ');
		}
		Row(label, a_frame);
	}
}

#else

#	include <cstdint>
#	include <filesystem>
#	include <string_view>

// Release builds compile the probe out.
namespace MemProbe
{
	inline void Row(std::string_view, std::uint32_t = 0) {}
	inline void Start(const std::filesystem::path&) {}
	inline void Mark(std::string_view, std::uint32_t) {}
}

#endif
