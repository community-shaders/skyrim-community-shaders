#pragma once

#include "RenderGraph/Fatal.h"

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>

/**
* @brief Checks of the engine code a port patches or reads, before it patches. A call-site thunk that calls on takes another
* plugin's hook at its site (RequireChainedCall) and logs it. Otherwise, when the bytes are not the engine's (another plugin
* patched them, or the runtime differs), the game stops at startup with a message that names the port, what it checked and the
* address relative to the module. A port that can do without a patch another plugin's hook covers says so where it checks.
*/
namespace RenderGraph::Engine::CodeCheck
{
	/** @brief a_site relative to the game module, for messages. */
	inline std::uintptr_t Offset(std::uintptr_t a_site) noexcept
	{
		return a_site - REL::Module::get().base();
	}

	/** @brief Where a rel32 call or jump at a_site goes. */
	inline std::uintptr_t BranchTarget(std::uintptr_t a_site) noexcept
	{
		std::int32_t relative = 0;
		std::memcpy(&relative, reinterpret_cast<const void*>(a_site + 1), sizeof(relative));
		return a_site + 5 + relative;
	}

	/**
	* @brief Where code at a_address leads, through JMP rel32 (E9), JMP rel8 (EB) and absolute-jump trampolines (FF 25), a few hops at
	* most: the first instruction that is not one of them. The address must be readable code.
	*/
	inline std::uintptr_t FollowJumps(std::uintptr_t a_address) noexcept
	{
		for (int hop = 0; hop < 8 && a_address; ++hop) {
			const auto* code = reinterpret_cast<const std::uint8_t*>(a_address);
			if (code[0] == 0xE9)
				a_address = BranchTarget(a_address);
			else if (code[0] == 0xEB)
				a_address = a_address + 2 + static_cast<std::int8_t>(code[1]);
			else if (code[0] == 0xFF && code[1] == 0x25) {
				std::int32_t displacement = 0;
				std::memcpy(&displacement, code + 2, sizeof(displacement));
				std::memcpy(&a_address, reinterpret_cast<const void*>(a_address + 6 + static_cast<std::intptr_t>(displacement)), sizeof(a_address));
			} else
				break;
		}
		return a_address;
	}

	/** @brief The module a_address lies in, or null. */
	inline HMODULE ModuleAt(std::uintptr_t a_address) noexcept
	{
		HMODULE module = nullptr;
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_address), &module))
			return nullptr;
		return module;
	}

	/** @brief Community Shaders' own module. */
	inline HMODULE OwnModule() noexcept
	{
		static const HMODULE own = ModuleAt(reinterpret_cast<std::uintptr_t>(&ModuleAt));
		return own;
	}

	/** @brief Whether a_address lies in a_module. */
	inline bool InModule(std::uintptr_t a_address, HMODULE a_module) noexcept
	{
		return a_module && ModuleAt(a_address) == a_module;
	}

	/** @brief The file name of the module a_address leads to (through FollowJumps), or the address when it is in no module. */
	inline std::string ModuleName(std::uintptr_t a_address)
	{
		a_address = FollowJumps(a_address);
		char path[MAX_PATH]{};
		if (const auto module = ModuleAt(a_address); module && GetModuleFileNameA(module, path, MAX_PATH)) {
			const std::string_view name(path);
			const auto cut = name.find_last_of("\\/");
			return std::string(cut == std::string_view::npos ? name : name.substr(cut + 1));
		}
		return fmt::format("{:#x} (no module)", a_address);
	}

	/** @brief Whether a_address lies in the game's code section. */
	inline bool InGameCode(std::uintptr_t a_address) noexcept
	{
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		return a_address >= text.address() && a_address < text.address() + text.size();
	}

	/**
	* @brief Whether a_address is another module's hook: it leads, through FollowJumps, into a loaded module that is not the game.
	* Community Shaders' own module counts too, since its hooks call on like any other plugin's.
	*/
	inline bool IsHook(std::uintptr_t a_address) noexcept
	{
		const auto module = ModuleAt(FollowJumps(a_address));
		return module && reinterpret_cast<std::uintptr_t>(module) != REL::Module::get().base();
	}

	/** @brief Whether code at a_address starts with a jump (E9, or FF 25) to another module's hook. */
	inline bool StartsWithHook(std::uintptr_t a_address) noexcept
	{
		const auto* code = reinterpret_cast<const std::uint8_t*>(a_address);
		return (code[0] == 0xE9 || (code[0] == 0xFF && code[1] == 0x25)) && IsHook(a_address);
	}

	/**
	* @brief The first rel32 call or jump in [a_begin, a_end) that goes to another module's hook, or 0. A scan for patches inside a
	* function: a plugin that rewrote an instruction there jumps to its own code. CS's own hooks are skipped.
	*/
	inline std::uintptr_t ForeignBranchIn(std::uintptr_t a_begin, std::uintptr_t a_end) noexcept
	{
		for (auto at = a_begin; at + 5 <= a_end; ++at) {
			const auto op = *reinterpret_cast<const std::uint8_t*>(at);
			if (op != 0xE8 && op != 0xE9)
				continue;
			const auto target = BranchTarget(at);
			if (InGameCode(target))
				continue;
			// A target that is not committed code is just bytes that look like a branch.
			MEMORY_BASIC_INFORMATION info{};
			if (!VirtualQuery(reinterpret_cast<LPCVOID>(target), &info, sizeof(info)) || info.State != MEM_COMMIT ||
				!(info.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
				continue;
			const auto module = ModuleAt(FollowJumps(target));
			if (module && module != OwnModule() && reinterpret_cast<std::uintptr_t>(module) != REL::Module::get().base())
				return at;
		}
		return 0;
	}

	/** @brief Whether a_site is a rel32 CALL to a_target. */
	inline bool IsCallTo(std::uintptr_t a_site, std::uintptr_t a_target) noexcept
	{
		return *reinterpret_cast<const std::uint8_t*>(a_site) == 0xE8 && BranchTarget(a_site) == a_target;
	}

	/** @brief Fatal unless the byte at a_site is a_opcode (0xE8 for a call, 0xE9 for a jump). */
	inline void RequireOpcode(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::uint8_t a_opcode)
	{
		const auto found = *reinterpret_cast<const std::uint8_t*>(a_site);
		if (found != a_opcode)
			::RenderGraph::Fatal(a_port, fmt::format("{} at {:#x} is not the engine's code (byte {:#04x}, not {:#04x}); another plugin may have patched it",
											 a_what, Offset(a_site), found, a_opcode));
	}

	/** @brief Fatal unless a_site is a rel32 call or jump (a_opcode) to a_target. */
	inline void RequireBranch(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::uint8_t a_opcode, std::uintptr_t a_target)
	{
		RequireOpcode(a_port, a_what, a_site, a_opcode);
		if (const auto target = BranchTarget(a_site); target != a_target)
			::RenderGraph::Fatal(a_port, fmt::format("{} at {:#x} goes to {:#x}, not the engine's {:#x}; another plugin may have patched it", a_what, Offset(a_site),
											 Offset(target), Offset(a_target)));
	}

	/** @brief Fatal unless a_site is a rel32 CALL to a_target. */
	inline void RequireCall(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::uintptr_t a_target)
	{
		RequireBranch(a_port, a_what, a_site, 0xE8, a_target);
	}

	/**
	* @brief A call-site thunk that chains: CS's thunk will call whatever the call at a_site holds. Fatal unless a_site is a rel32 CALL
	* to a_engine (with 0: to any function in the game's code), or to another module's hook. A hook is logged with its module, and
	* the thunk calls through it. A call to some other engine function, or to code in no module, is a real mismatch.
	* Returns whether the call goes to a hook.
	*/
	inline bool RequireChainedCall(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::uintptr_t a_engine = 0)
	{
		RequireOpcode(a_port, a_what, a_site, 0xE8);
		const auto target = BranchTarget(a_site);
		if (a_engine ? target == a_engine : InGameCode(target))
			return false;
		if (a_engine && FollowJumps(target) == a_engine)
			return false;
		if (IsHook(target)) {
			logger::info("[{}] {} at {:#x} is hooked by {}; CS's hook calls through it", a_port, a_what, Offset(a_site), ModuleName(target));
			return true;
		}
		::RenderGraph::Fatal(a_port, fmt::format("{} at {:#x} calls {} instead of the engine's {}; this is not the engine's code and not a plugin's hook",
										 a_what, Offset(a_site), InGameCode(target) ? fmt::format("{:#x}", Offset(target)) : ModuleName(target),
										 a_engine ? fmt::format("{:#x}", Offset(a_engine)) : std::string("function")));
	}

	/**
	* @brief For a call-site thunk that skips its call on some passes. When the call or jump at a_site goes to another module's hook,
	* CS's thunk wraps that hook, so the skip skips the hook too. Logs it, naming the module and the site: CS skips the call a_when,
	* so the hook a_effect. Call it once per site, where the thunk is written. Returns whether a hook is there.
	*/
	inline bool NoteSkippedHook(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::string_view a_when, std::string_view a_effect)
	{
		const auto op = *reinterpret_cast<const std::uint8_t*>(a_site);
		if (op != 0xE8 && op != 0xE9)
			return false;
		const auto target = BranchTarget(a_site);
		if (InGameCode(target) || !IsHook(target))
			return false;
		logger::warn("[{}] {} at {:#x} is hooked by {}; CS skips that call {}, so the hook {}", a_port, a_what, Offset(a_site), ModuleName(target), a_when, a_effect);
		return true;
	}

	/** @brief Fatal unless a_site holds a_bytes. */
	inline void RequireBytes(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::span<const std::uint8_t> a_bytes)
	{
		if (std::memcmp(reinterpret_cast<const void*>(a_site), a_bytes.data(), a_bytes.size()) != 0)
			::RenderGraph::Fatal(a_port, fmt::format("{} at {:#x} is not the engine's code; another plugin may have patched it", a_what, Offset(a_site)));
	}

	inline void RequireBytes(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::initializer_list<std::uint8_t> a_bytes)
	{
		RequireBytes(a_port, a_what, a_site, std::span<const std::uint8_t>(a_bytes.begin(), a_bytes.size()));
	}
}
