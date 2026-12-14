#pragma once

#include <cstdint>

/**
 * @brief The process's memory as the kernel reports it, in every mode (plain D3D11, DXVK, native) and every build.
 *
 * The GPU figures come from D3DKMTQueryVideoMemoryInfo: this process's use of an adapter's local (video) and non-local
 * (system memory the GPU maps) segment groups, against the budgets the video memory manager gives it. They do not depend on
 * the graphics API or on any allocator's own accounting. The process figures come from GetProcessMemoryInfo, the machine's
 * from GlobalMemoryStatusEx.
 */
namespace Vram::ProcessMemory
{
	/** @brief This process's use of one adapter. All zero when the kernel cannot be asked. */
	struct Gpu
	{
		bool valid = false;
		std::uint32_t luidLow = 0;
		std::int32_t luidHigh = 0;
		std::uint64_t localUsage = 0, localBudget = 0, localReservation = 0, localAvailable = 0;
		std::uint64_t nonLocalUsage = 0, nonLocalBudget = 0, nonLocalReservation = 0, nonLocalAvailable = 0;
	};

	/**
	 * @brief An adapter's clocks, power and temperature. Zero where the driver does not report a value. A game at the same frame
	 * rate and settings can run at different clocks under another API, which no timing of the game's own work shows.
	 */
	struct GpuClocks
	{
		std::uint32_t engineMHz = 0;  // the 3D engine's
		std::uint32_t memoryMHz = 0;
		float powerPercent = 0.0f;  // of the board's power limit
		float temperatureC = 0.0f;
	};

	/** @brief This process's own memory. */
	struct Process
	{
		bool valid = false;
		std::uint64_t workingSet = 0, peakWorkingSet = 0;
		std::uint64_t privateBytes = 0;  // the commit charge (PrivateUsage)
		std::uint64_t pagefileUsage = 0, peakPagefileUsage = 0;
		std::uint64_t pageFaults = 0;
	};

	/** @brief The machine's memory. */
	struct System
	{
		bool valid = false;
		std::uint32_t memoryLoad = 0;  // percent of physical memory in use
		std::uint64_t ramTotal = 0, ramAvailable = 0;
		std::uint64_t commitLimit = 0, commitAvailable = 0;  // the commit limit (RAM plus page files) and what is left of it
		std::uint64_t virtualTotal = 0, virtualAvailable = 0;  // this process's user address space
	};

	/**
	 * @brief This process's use of the adapter with LUID (a_luidLow, a_luidHigh), or with both zero, of the adapter it uses
	 * most (a machine also has an integrated GPU and the software adapter). Any thread.
	 */
	Gpu ReadGpu(std::uint32_t a_luidLow = 0, std::int32_t a_luidHigh = 0);

	/** @brief The clocks of the adapter ReadGpu picks for the same arguments. Any thread. The driver can take a millisecond to answer. */
	GpuClocks ReadGpuClocks(std::uint32_t a_luidLow = 0, std::int32_t a_luidHigh = 0);

	/** @brief This process's own memory. Any thread. */
	Process ReadProcess();

	/** @brief The machine's memory. Any thread. */
	System ReadSystem();
}
