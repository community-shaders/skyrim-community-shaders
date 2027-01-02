#include "Diagnostics/Memory/AddressSpace.h"

#include "Diagnostics/Capture/Helpers.h"
#include "Utils/Clocks.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/HeldBytes.h"
#include "Utils/Modules.h"

#include <BasicTelemetry/ProcessMemory.h>

#include <Psapi.h>

#include <algorithm>
#include <array>
#include <ranges>
#include <unordered_map>

namespace Diagnostics::Memory
{
	namespace
	{
		constexpr double kMiB = 1024.0 * 1024.0;
		constexpr std::uint64_t kLargestStack = 64ull << 20;

		enum Rule : std::uint32_t
		{
			kVideo,
			kGameHeap,
			kProcessHeap,
			kOtherHeaps,
			kLargeBlocks,
			kStacks,
			kModules,
			kFiles,
			kShared,
			kUnknown,
			kFixedRules,  // the arenas follow, one owner for each module
		};

		std::vector<Owner> FixedOwners()
		{
			std::vector<Owner> owners(kFixedRules);
			owners[kVideo] = { .name = "video memory", .note = "write-combined: what Windows keeps ready to move video memory to, and upload buffers. It is commit, not RAM in use" };
			owners[kGameHeap] = { .name = "TBB allocator", .note = "the game's own allocations with Engine Fixes, free memory it keeps included" };
			owners[kProcessHeap] = { .name = "process heap", .note = "malloc and new of CS, most plugins, drivers and the C++ runtime. The switch CS_MEMORY_PROFILE splits it" };
			owners[kOtherHeaps] = { .name = "other Windows heaps", .note = "heaps a module made for itself" };
			owners[kLargeBlocks] = { .name = "large heap blocks", .note = "single blocks of half a megabyte and more of any Windows heap" };
			owners[kStacks] = { .name = "thread stacks", .note = "" };
			owners[kModules] = { .name = "modules", .note = "programs' code and data. Only pages they wrote are private" };
			owners[kFiles] = { .name = "mapped files", .note = "Windows' file cache holds these, and drops them when RAM is short" };
			owners[kShared] = { .name = "shared memory", .note = "mappings without a file" };
			owners[kUnknown] = { .name = "unknown", .note = "memory with no header a rule knows: a plugin's, a driver's or the game's own VirtualAlloc. address-space.csv lists the largest" };
			return owners;
		}

		/** @brief Copies memory another thread may free meanwhile. */
		template <class T>
		bool Peek(std::uintptr_t a_address, T& a_value)
		{
			SIZE_T read = 0;
			return ::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<const void*>(a_address), &a_value, sizeof(T), &read) && read == sizeof(T);
		}

		using Header = std::array<std::uint64_t, 8>;

		/** @brief Whose memory it is by the header at a_first: a Rule, or a module whose code the header points to (a driver's own mimalloc). */
		std::pair<Rule, HMODULE> OfPrivate(const Allocation& a_allocation, std::uintptr_t a_first)
		{
			if (a_allocation.writeCombined * 2 > a_allocation.committed)
				return { kVideo, nullptr };
			const auto total = a_allocation.committed + a_allocation.reserved;
			if (a_allocation.guard && total <= kLargestStack)
				return { kStacks, nullptr };
			Header header{};
			if (!Peek(a_first, header))
				return { kUnknown, nullptr };
			// _HEAP_SEGMENT: the signature at 0x10 and its heap at 0x28. _SEGMENT_HEAP has its own signature at the same place.
			const auto signature = static_cast<std::uint32_t>(header[2]);
			if (signature == 0xFFEEFFEE)
				return { header[5] == reinterpret_cast<std::uint64_t>(::GetProcessHeap()) ? kProcessHeap : kOtherHeaps, nullptr };
			if (signature == 0xDDEEDDEE)
				return { kOtherHeaps, nullptr };
			// _HEAP_VIRTUAL_ALLOC_ENTRY: the committed and the reserved size at 0x20 and 0x28. Up to 15 pages before it are left reserved.
			if (header[4] == a_allocation.committed && header[5] >= header[4] && header[5] <= total)
				return { kLargeBlocks, nullptr };
			// TBB's MemRegion: its neighbours, then the size it asked for and its largest block.
			if (header[2] <= total && total - header[2] < 0x10000 && header[3] && header[3] < header[2])
				return { kGameHeap, nullptr };
			for (const auto value : header)
				if (const auto module = value ? Util::ModuleAt(value) : nullptr)  // Windows answers 0 with the game's module
					return { kUnknown, module };
			return { kUnknown, nullptr };
		}

		std::string MappedFile(std::uintptr_t a_base)
		{
			std::wstring path(1024, L'\0');
			path.resize(::K32GetMappedFileNameW(::GetCurrentProcess(), reinterpret_cast<void*>(a_base), path.data(), static_cast<DWORD>(path.size())));
			// Without its folder, which can hold the user's name.
			return Util::PathHelpers::ToUtf8(std::filesystem::path(path).filename());
		}

		/** @brief Adds the pages in RAM to a_resident, and to a_unshared, when given, those that are no longer shared with the file. */
		void AddResident(std::uintptr_t a_base, std::uint64_t a_bytes, std::vector<PSAPI_WORKING_SET_EX_INFORMATION>& a_pages, std::uint64_t& a_resident, std::uint64_t* a_unshared)
		{
			constexpr std::uint64_t kPage = 4096;
			for (std::uint64_t done = 0; done < a_bytes;) {
				const auto count = std::min<std::uint64_t>(a_pages.size(), (a_bytes - done) / kPage);
				if (!count)
					return;
				for (std::uint64_t i = 0; i < count; ++i)
					a_pages[i].VirtualAddress = reinterpret_cast<void*>(a_base + done + i * kPage);
				if (::K32QueryWorkingSetEx(::GetCurrentProcess(), a_pages.data(), static_cast<DWORD>(count * sizeof(a_pages[0]))))
					for (std::uint64_t i = 0; i < count; ++i) {
						const auto& page = a_pages[i].VirtualAttributes;
						if (!page.Valid)
							continue;
						a_resident += kPage;
						if (a_unshared && !page.Shared)
							*a_unshared += kPage;
					}
				done += count * kPage;
			}
		}

		std::string ProtectText(DWORD a_protect)
		{
			static constexpr std::pair<DWORD, const char*> kNames[] = { { PAGE_NOACCESS, "NOACCESS" }, { PAGE_READONLY, "R" }, { PAGE_READWRITE, "RW" }, { PAGE_WRITECOPY, "WC" },
				{ PAGE_EXECUTE, "X" }, { PAGE_EXECUTE_READ, "RX" }, { PAGE_EXECUTE_READWRITE, "RWX" }, { PAGE_EXECUTE_WRITECOPY, "WCX" } };
			const auto* const known = std::ranges::find(kNames, a_protect & 0xFF, &std::pair<DWORD, const char*>::first);
			std::string text = known != std::end(kNames) ? known->second : fmt::format("{:#x}", a_protect & 0xFF);
			if (a_protect & PAGE_GUARD)
				text += "+GUARD";
			if (a_protect & PAGE_NOCACHE)
				text += "+NOCACHE";
			if (a_protect & PAGE_WRITECOMBINE)
				text += "+WRITECOMBINE";
			return text;
		}

		const char* TypeText(std::uint32_t a_type)
		{
			return a_type == MEM_PRIVATE ? "private" : a_type == MEM_MAPPED ? "mapped" :
			                                       a_type == MEM_IMAGE      ? "image" :
			                                                                  "other";
		}

		/** @brief Whether committed pages count against RAM and page file. A module's do once they were written: the writable
		 *  ones here, and WalkAddressSpace adds those that were protected again, as far as they are in RAM. */
		bool IsPrivate(const MEMORY_BASIC_INFORMATION& a_region)
		{
			if (a_region.Type == MEM_PRIVATE)
				return true;
			const auto access = a_region.Protect & 0xFF;
			return a_region.Type == MEM_IMAGE && (access == PAGE_READWRITE || access == PAGE_EXECUTE_READWRITE);
		}
	}

	AddressSpace WalkAddressSpace()
	{
		const auto begun = Util::ClockNs();
		AddressSpace space;
		struct Walked
		{
			Allocation allocation;
			std::uintptr_t first = 0;
			std::uint64_t privateBytes = 0;
		};
		std::vector<Walked> walked;
		struct Part
		{
			std::uintptr_t base;
			std::uint64_t bytes;
			std::size_t allocation;
			bool image;  // of a module, and not counted as private by its protection
		};
		std::vector<Part> parts;  // whose pages are asked about: not the write-combined ones, which are never in the working set
		SYSTEM_INFO info{};
		::GetSystemInfo(&info);
		auto address = reinterpret_cast<std::uintptr_t>(info.lpMinimumApplicationAddress);
		const auto end = reinterpret_cast<std::uintptr_t>(info.lpMaximumApplicationAddress);
		MEMORY_BASIC_INFORMATION region{};
		while (address < end && ::VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) == sizeof(region)) {
			const auto base = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
			const auto size = static_cast<std::uint64_t>(region.RegionSize);
			if (region.State != MEM_FREE) {
				const auto allocationBase = reinterpret_cast<std::uintptr_t>(region.AllocationBase);
				// The regions of one allocation follow each other.
				if (walked.empty() || walked.back().allocation.base != allocationBase)
					walked.push_back({ .allocation = { .base = allocationBase, .type = region.Type } });
				auto& [allocation, first, privateBytes] = walked.back();
				if (region.State == MEM_COMMIT) {
					if (!allocation.regions) {
						allocation.protect = region.Protect;
						first = base;
					}
					++allocation.regions;
					allocation.committed += size;
					if (region.Protect & PAGE_WRITECOMBINE)
						allocation.writeCombined += size;
					else if (!(region.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
						parts.push_back({ base, size, walked.size() - 1, region.Type == MEM_IMAGE && !IsPrivate(region) });
					if (region.Protect & PAGE_GUARD)
						allocation.guard = true;
					if (IsPrivate(region))
						privateBytes += size;
					space.committed += size;
				} else {
					allocation.reserved += size;
					space.reserved += size;
				}
			}
			const auto next = base + size;
			if (next <= address)
				break;
			address = next;
		}
		space.walkMs = static_cast<double>(Util::ClockNs() - begun) * 1e-6;

		const auto asked = Util::ClockNs();
		std::vector<PSAPI_WORKING_SET_EX_INFORMATION> pages(8192);
		for (const auto& part : parts) {
			auto& of = walked[part.allocation];
			AddResident(part.base, part.bytes, pages, of.allocation.resident, part.image ? &of.privateBytes : nullptr);
		}
		space.residentMs = static_cast<double>(Util::ClockNs() - asked) * 1e-6;

		space.owners = FixedOwners();
		std::unordered_map<HMODULE, std::uint32_t> arenas;
		for (auto& [allocation, first, privateBytes] : walked) {
			std::uint32_t rule = kUnknown;
			if (allocation.type == MEM_IMAGE)
				rule = kModules;
			else if (allocation.type == MEM_MAPPED)
				rule = MappedFile(allocation.base).empty() ? kShared : kFiles;
			else if (allocation.committed) {
				const auto [found, module] = OfPrivate(allocation, first);
				if (module) {
					const auto [it, added] = arenas.try_emplace(module, static_cast<std::uint32_t>(space.owners.size()));
					if (added)
						space.owners.push_back({ .name = fmt::format("arenas of {}", Util::ModuleFileName(module)), .note = "memory this module took for itself" });
					rule = it->second;
				} else
					rule = found;
			}
			allocation.owner = rule;
			auto& owner = space.owners[rule];
			++owner.allocations;
			owner.committed += allocation.committed;
			owner.reserved += allocation.reserved;
			owner.privateBytes += privateBytes;
			owner.resident += allocation.resident;
			space.privateBytes += privateBytes;
		}

		space.allocations.reserve(walked.size());
		for (const auto& each : walked)
			space.allocations.push_back(each.allocation);
		std::ranges::stable_sort(space.allocations, std::greater{}, &Allocation::committed);
		return space;
	}

	std::vector<Heap> SumHeaps()
	{
		std::vector<HANDLE> handles(64);
		for (;;) {
			const auto count = ::GetProcessHeaps(static_cast<DWORD>(handles.size()), handles.data());
			const bool all = count <= handles.size();
			handles.resize(count);
			if (all)
				break;
		}
		std::vector<Heap> heaps;
		for (const auto handle : handles) {
			auto& heap = heaps.emplace_back(Heap{ .handle = reinterpret_cast<std::uintptr_t>(handle), .process = handle == ::GetProcessHeap() });
			HEAP_SUMMARY summary{ .cb = sizeof(HEAP_SUMMARY) };
			if (::HeapSummary(handle, 0, &summary)) {
				heap.summed = true;
				heap.allocated = summary.cbAllocated;
				heap.committed = summary.cbCommitted;
				heap.reserved = summary.cbReserved;
			}
		}
		std::ranges::stable_sort(heaps, std::greater{}, &Heap::committed);
		return heaps;
	}

	std::string OwnersJson(const AddressSpace& a_space, const std::vector<Heap>& a_heaps)
	{
		const auto process = basic_telemetry::process_memory::ReadProcess();
		nlohmann::json j;
		j["note"] =
			"MB. committed: memory with something behind it; private: of that, what counts against the machine's RAM and page file; resident: in RAM "
			"now. Owners are told apart by what lies at the start of each allocation, so the process heap is one owner whoever allocated from it";
		j["totals"] = { { "privateBytesMB", process.privateBytes / kMiB }, { "workingSetMB", process.workingSet / kMiB }, { "walkedPrivateMB", a_space.privateBytes / kMiB },
			{ "walkedCommittedMB", a_space.committed / kMiB }, { "reservedMB", a_space.reserved / kMiB }, { "walkMs", a_space.walkMs }, { "residentMs", a_space.residentMs } };
		auto& owners = j["owners"] = nlohmann::json::array();
		// Largest first, with the unknown at the end, so it can't be overlooked.
		std::vector<const Owner*> sorted;
		for (const auto& owner : a_space.owners)
			sorted.push_back(&owner);
		std::ranges::stable_sort(sorted, std::greater{}, [&](const Owner* a_owner) { return std::pair(a_owner != &a_space.owners[kUnknown], a_owner->committed); });
		for (const auto* owner : sorted)
			owners.push_back({ { "name", owner->name }, { "privateMB", owner->privateBytes / kMiB }, { "committedMB", owner->committed / kMiB }, { "residentMB", owner->resident / kMiB },
				{ "reservedMB", owner->reserved / kMiB }, { "allocations", owner->allocations }, { "note", owner->note } });
		// Part of the owners above, mostly of the process heap and the game's allocator.
		auto& counted = j["countedBySystems"] = nlohmann::json::object();
		Util::HeldBytes::ForEach([&](std::string_view a_name, std::uint64_t a_bytes) { counted[std::string(a_name)] = a_bytes / kMiB; });
		auto& heaps = j["heaps"] = nlohmann::json::array();
		for (const auto& heap : a_heaps)
			if (heap.summed)
				heaps.push_back({ { "handle", fmt::format("{:#x}", heap.handle) }, { "processHeap", heap.process }, { "allocatedMB", heap.allocated / kMiB },
					{ "committedMB", heap.committed / kMiB }, { "freeMB", (heap.committed - std::min(heap.allocated, heap.committed)) / kMiB } });
		return Capture::JsonText(j);
	}

	std::string AddressSpaceCsv(const AddressSpace& a_space)
	{
		constexpr std::size_t kLargest = 400;
		std::string out = "name,owner,type,protect,regions,committed_bytes,resident_bytes,base\n";
		for (const auto& allocation : a_space.allocations | std::views::take(kLargest)) {
			const auto name = allocation.type == MEM_IMAGE  ? Util::ModuleFileName(Util::ModuleAt(allocation.base)) :
			                  allocation.type == MEM_MAPPED ? MappedFile(allocation.base) :
			                                                  std::string{};
			out += fmt::format("{},{},{},{},{},{},{},{:#x}\n", Util::CsvField(name), Util::CsvField(a_space.owners[allocation.owner].name), TypeText(allocation.type),
				ProtectText(allocation.protect), allocation.regions, allocation.committed, allocation.resident, allocation.base);
		}
		return out;
	}

	std::string WriteFiles()
	{
		const auto directory = logger::log_directory();
		if (!directory)
			return {};
		const auto space = WalkAddressSpace();
		const auto stem = "CommunityShaders-Memory-" + Util::FileStamp();
		const auto json = *directory / (stem + ".json");
		const bool written = Util::FileHelpers::WriteFileAtomically(json, OwnersJson(space, SumHeaps()), "memory owners") &&
		                     Util::FileHelpers::WriteFileAtomically(*directory / (stem + ".csv"), AddressSpaceCsv(space), "address space");
		return written ? Util::PathHelpers::ToUtf8(json) : std::string{};
	}
}
