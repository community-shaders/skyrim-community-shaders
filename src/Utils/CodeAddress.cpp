#include "Utils/CodeAddress.h"

#include "Utils/Modules.h"

#include <algorithm>
#include <cstring>

namespace Util::CodeAddress
{
	namespace
	{
		struct ImageRange
		{
			std::uintptr_t begin = 0, end = 0;

			explicit ImageRange(std::uintptr_t a_base) :
				begin(a_base)
			{
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(a_base);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(a_base + dos->e_lfanew);
				end = a_base + nt->OptionalHeader.SizeOfImage;
			}

			bool Holds(const void* a_address) const
			{
				const auto address = reinterpret_cast<std::uintptr_t>(a_address);
				return address >= begin && address < end;
			}
		};

		const ImageRange& GameImage()
		{
			static const ImageRange range(REL::Module::get().base());
			return range;
		}

		/** @brief The nearest Address Library ID at or before the offset, within the engine's longest function. */
		bool GameId(std::uint64_t a_offset, std::uint64_t& a_id, std::uint64_t& a_within)
		{
			constexpr std::uint64_t kLongestFunction = 0x4000;
			static const REL::Offset2ID table;
			auto after = std::upper_bound(table.begin(), table.end(), a_offset, [](std::uint64_t a_value, const auto& a_entry) { return a_value < a_entry.offset; });
			if (after == table.begin())
				return false;
			--after;
			if (a_offset - after->offset >= kLongestFunction)
				return false;
			a_id = after->id;
			a_within = a_offset - after->offset;
			return true;
		}

		template <class T>
		T Load(const std::uint8_t* a_at) noexcept
		{
			T value;
			std::memcpy(&value, a_at, sizeof(value));
			return value;
		}
	}

	bool IsReadable(const void* a_address, std::size_t a_size) noexcept
	{
		const auto begin = reinterpret_cast<std::uintptr_t>(a_address);
		const auto end = begin + a_size;
		if (end < begin)
			return false;  // it would run past the last address
		for (auto at = begin; at < end;) {
			MEMORY_BASIC_INFORMATION info{};
			if (!::VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) || info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
				return false;
			at = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
		}
		return true;
	}

	bool IsExecutable(const void* a_address) noexcept
	{
		MEMORY_BASIC_INFORMATION info{};
		return ::VirtualQuery(a_address, &info, sizeof(info)) && info.State == MEM_COMMIT &&
		       (info.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
	}

	bool IsOwnCode(const void* a_address) noexcept
	{
		static const ImageRange own(reinterpret_cast<std::uintptr_t>(ModuleAt(reinterpret_cast<const void*>(&GameImage))));
		return own.Holds(a_address);
	}

	bool IsGameCode(const void* a_address) noexcept { return GameImage().Holds(a_address); }

	const void* JumpTarget(const void* a_code) noexcept
	{
		const auto* const code = static_cast<const std::uint8_t*>(a_code);
		if (code[0] == 0xE9)  // jmp rel32
			return code + 5 + Load<std::int32_t>(code + 1);
		if (code[0] == 0xEB)  // jmp rel8
			return code + 2 + Load<std::int8_t>(code + 1);
		if (code[0] == 0xFF && code[1] == 0x25) {  // jmp [rip+disp32]
			const auto* const slot = code + 6 + Load<std::int32_t>(code + 2);
			return IsReadable(slot, sizeof(void*)) ? Load<const void*>(slot) : nullptr;
		}
		if (code[0] == 0x48 && code[1] == 0xB8 && code[10] == 0xFF && code[11] == 0xE0)  // mov rax, imm64; jmp rax
			return Load<const void*>(code + 2);
		return nullptr;
	}

	const void* FollowJumps(const void* a_address) noexcept
	{
		for (int hop = 0; hop < 8 && IsExecutable(a_address) && IsReadable(a_address, kLongestJump); ++hop) {
			const void* const next = JumpTarget(a_address);
			if (!next)
				break;
			a_address = next;
		}
		return a_address;
	}

	const void* PastStubs(const void* a_code) noexcept
	{
		for (int hop = 0; hop < 4 && !FunctionStart(a_code) && IsReadable(a_code, kLongestJump); ++hop) {
			const void* const next = JumpTarget(a_code);
			if (!next)
				break;
			a_code = next;
		}
		return a_code;
	}

	const void* FunctionStart(const void* a_address) noexcept
	{
		DWORD64 base = 0;
		const auto* function = ::RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(a_address), &base, nullptr);
		for (int i = 0; function && i < 32; ++i) {
			// An odd UnwindData points at another entry instead of unwind info.
			if (function->UnwindData & 1) {
				function = reinterpret_cast<const RUNTIME_FUNCTION*>(base + (function->UnwindData & ~1u));
				continue;
			}
			const auto* info = reinterpret_cast<const std::uint8_t*>(base + function->UnwindData);
			constexpr std::uint8_t kChainInfo = 0x4;  // UNW_FLAG_CHAININFO
			if (!((info[0] >> 3) & kChainInfo))
				break;
			const std::uint32_t codes = (info[2] + 1u) & ~1u;
			function = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + codes * 2);
		}
		return function ? reinterpret_cast<const void*>(base + function->BeginAddress) : nullptr;
	}

	bool GameFunction(const void* a_address, std::uint64_t& a_id, std::uint64_t& a_within)
	{
		return IsGameCode(a_address) && GameId(reinterpret_cast<std::uintptr_t>(a_address) - GameImage().begin, a_id, a_within);
	}

	std::string ModuleNameAt(const void* a_address)
	{
		const HMODULE module = ModuleAt(a_address);
		return module ? ModuleFileName(module) : std::string("code outside any module");
	}

	std::string Describe(const void* a_address)
	{
		if (!ModuleAt(a_address))
			return fmt::format("{} (no module)", fmt::ptr(a_address));
		const auto place = ModuleOffset(a_address);
		if (std::uint64_t id = 0, within = 0; GameFunction(a_address, id, within))
			return fmt::format("{} (ID {}+{:#x})", place, id, within);
		if (IsGameCode(a_address))
			return fmt::format("{} (no Address Library ID)", place);
		return IsOwnCode(a_address) ? place : fmt::format("{} (another plugin)", place);
	}

	std::string DescribeTarget(const void* a_address)
	{
		if (!a_address)
			return "null";
		const void* const code = PastStubs(a_address);
		return ModuleAt(code) ? ModuleOffset(code) : fmt::format("{} (no module)", fmt::ptr(code));
	}
}
