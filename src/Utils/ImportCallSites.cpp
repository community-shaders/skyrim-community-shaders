#include "ImportCallSites.h"

#include <cstring>

namespace Util
{
	namespace
	{
		void** FindImportSlot(std::byte* a_base, const char* a_dll, const char* a_function)
		{
			const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(a_base);
			const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(a_base + dos->e_lfanew);
			const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (!dir.VirtualAddress)
				return nullptr;

			for (auto desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(a_base + dir.VirtualAddress); desc->Name; ++desc) {
				if (_stricmp(reinterpret_cast<const char*>(a_base + desc->Name), a_dll) != 0 || !desc->OriginalFirstThunk)
					continue;
				const auto names = reinterpret_cast<const IMAGE_THUNK_DATA*>(a_base + desc->OriginalFirstThunk);
				const auto slots = reinterpret_cast<IMAGE_THUNK_DATA*>(a_base + desc->FirstThunk);
				for (std::size_t i = 0; names[i].u1.AddressOfData; ++i) {
					if (IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal))
						continue;
					const auto byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(a_base + names[i].u1.AddressOfData);
					if (std::strcmp(reinterpret_cast<const char*>(byName->Name), a_function) == 0)
						return reinterpret_cast<void**>(&slots[i].u1.Function);
				}
			}
			return nullptr;
		}
	}

	std::size_t RedirectImportCallSites(HMODULE a_module, const char* a_dll, const char* a_function, void* a_replacement)
	{
		const auto base = reinterpret_cast<std::byte*>(a_module);
		void** const iatSlot = FindImportSlot(base, a_dll, a_function);
		if (!iatSlot) {
			logger::warn("[Imports] {}!{} is not imported; call sites left as they are", a_dll, a_function);
			return 0;
		}

		const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
		const auto target = reinterpret_cast<std::intptr_t>(iatSlot);
		std::size_t callSites = 0, otherReferences = 0;

		auto section = IMAGE_FIRST_SECTION(nt);
		for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++section) {
			if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE))
				continue;
			std::byte* const begin = base + section->VirtualAddress;
			const std::size_t size = std::min<std::size_t>(section->Misc.VirtualSize, section->SizeOfRawData ? section->SizeOfRawData : section->Misc.VirtualSize);
			for (std::size_t i = 2; i + 4 <= size; ++i) {
				std::int32_t disp;
				std::memcpy(&disp, begin + i, sizeof(disp));
				// A rip-relative operand ending the instruction resolves against the next instruction.
				if (reinterpret_cast<std::intptr_t>(begin + i + 4) + disp != target)
					continue;
				const auto op = std::to_integer<unsigned>(begin[i - 2]);
				const auto modrm = std::to_integer<unsigned>(begin[i - 1]);
				const auto site = reinterpret_cast<std::uintptr_t>(begin + i - 2);
				if (op == 0xFF && modrm == 0x15)
					SKSE::GetTrampoline().write_call<6>(site, a_replacement);
				else if (op == 0xFF && modrm == 0x25)
					SKSE::GetTrampoline().write_branch<6>(site, a_replacement);
				else {
					++otherReferences;
					continue;
				}
				++callSites;
			}
		}

		const auto current = *iatSlot;
		logger::info("[Imports] {}!{}: {} call site(s) redirected off the IAT{}; the IAT holds {}{}",
			a_dll, a_function, callSites,
			otherReferences ? std::format(", {} other reference(s) still read it", otherReferences) : std::string{},
			static_cast<const void*>(current), current == a_replacement ? " (ours)" : "");
		return callSites;
	}
}
