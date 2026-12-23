#pragma once

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

// Replaces functions in the import tables of loaded modules, and puts them back. Nothing of the game (tests/EngineWaits).
//
// An import is a pointer the module calls through, so a swap is one aligned write: no thread has to stop, and no code changes. A swap is made
// only where the pointer is still the system's function. One another hook holds is left alone and named. The way back is a compare
// and exchange: a pointer someone wrote since stays, and with it their way through our function, which therefore must work for good.

namespace Scheduling::ImportSwap
{
	/** @brief A function: its name, the addresses it can be imported at (kernel32's and kernelbase's differ), and what replaces it. */
	struct Function
	{
		const char* name = nullptr;
		void* from[2]{};
		void* to = nullptr;
	};
	/** @brief An import that was found. */
	struct Found
	{
		void** at = nullptr;
		void* value = nullptr;
		std::size_t function = 0;
		bool foreign = false;  // it has the function's name and another hook's address
	};
	struct Slot
	{
		void** at = nullptr;
		void* original = nullptr;
		void* ours = nullptr;
	};

	namespace detail
	{
		/** @brief Reads another module's headers and tables. It holds nothing, since a fault in it is caught by its caller. */
		__declspec(noinline) inline void Walk(std::uintptr_t a_base, std::span<const Function> a_functions, std::vector<Found>& a_out)
		{
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(a_base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE)
				return;
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(a_base + dos->e_lfanew);
			if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT)
				return;
			const auto size = nt->OptionalHeader.SizeOfImage;
			const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (!directory.VirtualAddress || directory.VirtualAddress >= size)
				return;
			for (auto* entry = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(a_base + directory.VirtualAddress); entry->Name && entry->FirstThunk; ++entry) {
				if (entry->FirstThunk >= size)
					return;
				auto* slot = reinterpret_cast<void**>(a_base + entry->FirstThunk);
				const auto* name = entry->OriginalFirstThunk && entry->OriginalFirstThunk < size ? reinterpret_cast<const std::uint64_t*>(a_base + entry->OriginalFirstThunk) : nullptr;
				for (; *slot; ++slot, name = name ? name + 1 : nullptr) {
					std::string_view text;
					if (name && *name && !(*name & IMAGE_ORDINAL_FLAG64) && *name < size)
						text = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(a_base + *name)->Name;
					for (std::size_t i = 0; i < a_functions.size(); ++i) {
						const auto& function = a_functions[i];
						const bool ours = *slot == function.from[0] || *slot == function.from[1];
						if (!ours && text != function.name)
							continue;
						a_out.push_back({ slot, *slot, i, !ours });
						break;
					}
				}
			}
		}

		__declspec(noinline) inline void* Exchange(void** a_at, void* a_value, void* a_expected)
		{
			return ::InterlockedCompareExchangePointer(a_at, a_value, a_expected);
		}
	}

	/** @brief The imports of the module at a_base that a_functions names. False when its tables could not be read. */
	inline bool Find(std::uintptr_t a_base, std::span<const Function> a_functions, std::vector<Found>& a_out)
	{
		__try {
			detail::Walk(a_base, a_functions, a_out);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	/** @brief One write, where the pointer is a_expected. False when the page could not be written; a_found gets what the pointer was. */
	inline bool TryExchange(void** a_at, void* a_value, void* a_expected, void*& a_found)
	{
		// Another hook that writes into the same page at the same moment can take the write access away again.
		__try {
			a_found = detail::Exchange(a_at, a_value, a_expected);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	/** @brief Write access to the page of an import, given back as it was. */
	class Writable
	{
	public:
		explicit Writable(void* a_at)
		{
			MEMORY_BASIC_INFORMATION info{};
			if (!::VirtualQuery(a_at, &info, sizeof(info)) || info.State != MEM_COMMIT)
				return;
			constexpr DWORD kWrites = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
			constexpr DWORD kRuns = PAGE_EXECUTE | PAGE_EXECUTE_READ;
			if (info.Protect & kWrites)
				return;
			page = a_at;
			if (!::VirtualProtect(page, sizeof(void*), (info.Protect & kRuns) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &before))
				page = nullptr;
		}
		~Writable()
		{
			DWORD ignored = 0;
			if (page)
				::VirtualProtect(page, sizeof(void*), before, &ignored);
		}
		Writable(const Writable&) = delete;
		Writable& operator=(const Writable&) = delete;

	private:
		void* page = nullptr;
		DWORD before = 0;
	};

	/** @brief Calls a_write(item) for each of a_items with its page writable. a_items must be sorted by at. */
	template <class T, class F>
	void ByPage(std::span<T> a_items, F&& a_write)
	{
		const auto page = [](const T& a_item) { return reinterpret_cast<std::uintptr_t>(a_item.at) >> 12; };
		for (std::size_t i = 0; i < a_items.size();) {
			const Writable access(a_items[i].at);
			for (const auto first = page(a_items[i]); i < a_items.size() && page(a_items[i]) == first; ++i)
				a_write(a_items[i]);
		}
	}

	/** @brief Swaps a_found's imports, but for the foreign ones, and adds each to a_slots. Returns how many could not be written. */
	inline std::size_t Swap(std::vector<Found>& a_found, std::span<const Function> a_functions, std::vector<Slot>& a_slots)
	{
		std::size_t failed = 0;
		std::ranges::sort(a_found, {}, &Found::at);
		ByPage(std::span(a_found), [&](Found& a_item) {
			if (a_item.foreign)
				return;
			void* was = nullptr;
			auto* ours = a_functions[a_item.function].to;
			if (TryExchange(a_item.at, ours, a_item.value, was) && was == a_item.value)
				a_slots.push_back({ a_item.at, a_item.value, ours });
			else
				++failed;
		});
		return failed;
	}

	/** @brief Puts a_slots back. Returns those that stay: another hook wrote there since, or the page could not be written. */
	inline std::vector<Slot> Restore(std::vector<Slot> a_slots)
	{
		std::vector<Slot> left;
		std::ranges::sort(a_slots, {}, &Slot::at);
		ByPage(std::span(a_slots), [&](Slot& a_slot) {
			void* was = nullptr;
			if (!TryExchange(a_slot.at, a_slot.original, a_slot.ours, was) || (was != a_slot.ours && was != a_slot.original))
				left.push_back(a_slot);
		});
		return left;
	}
}
