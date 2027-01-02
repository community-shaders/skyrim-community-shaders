#pragma once

// Who holds the process's memory, from a walk of its address space: Windows' heaps, TBB's allocator and mimalloc keep a header at the
// start of each allocation.

#include <cstdint>
#include <string>
#include <vector>

namespace Diagnostics::Memory
{
	/** @brief Bytes. */
	struct Owner
	{
		std::string name;
		std::string note;  // what the name covers, for a reader who doesn't know the allocators
		std::uint64_t allocations = 0;
		std::uint64_t reserved = 0;      // address space without memory behind it
		std::uint64_t committed = 0;     // what counts against RAM and page file; a module's or a file's pages mostly don't
		std::uint64_t privateBytes = 0;  // of committed, what only this process can use: the commit charge
		std::uint64_t resident = 0;      // in RAM now
	};

	/** @brief One VirtualAlloc, mapping or module. */
	struct Allocation
	{
		std::uintptr_t base = 0;
		std::uint32_t type = 0;     // MEM_PRIVATE, MEM_MAPPED or MEM_IMAGE
		std::uint32_t protect = 0;  // of its first committed region
		std::uint32_t regions = 0;
		std::uint64_t committed = 0, reserved = 0, writeCombined = 0, resident = 0;
		bool guard = false;       // it has a guard page
		std::uint32_t owner = 0;  // index into AddressSpace::owners
	};

	struct AddressSpace
	{
		std::vector<Owner> owners;
		std::vector<Allocation> allocations;  // largest first
		std::uint64_t committed = 0, privateBytes = 0, reserved = 0;
		double walkMs = 0.0, residentMs = 0.0;
	};

	/** @brief A worker's work: a few hundred milliseconds, most of them to ask for each page whether it is in RAM. */
	AddressSpace WalkAddressSpace();

	/** @brief One of the process's Windows heaps. */
	struct Heap
	{
		std::uintptr_t handle = 0;
		bool process = false;  // the one the C++ runtimes of the game, CS and most plugins share
		bool summed = false;   // false: Windows gave no figures
		std::uint64_t allocated = 0, committed = 0, reserved = 0;
	};

	/**
	 * @brief The process's Windows heaps, largest first. Windows walks each under its lock, about 40 ms for a gigabyte, and allocations
	 * wait meanwhile: only after a capture's window.
	 */
	std::vector<Heap> SumHeaps();

	/** @brief memory-owners.json. */
	std::string OwnersJson(const AddressSpace& a_space, const std::vector<Heap>& a_heaps);
	/** @brief address-space.csv: the largest allocations, each with its owner and its module or file. */
	std::string AddressSpaceCsv(const AddressSpace& a_space);

	/** @brief Both files beside the log, for a test run or the menu's button. Returns the JSON's path, empty on failure. A worker. */
	std::string WriteFiles();
}
