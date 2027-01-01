#pragma once

#include "RenderGraph/Fatal.h"
#include "Utils/CodeAddress.h"
#include "Utils/Modules.h"

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>

/**
 * @brief Checks of the engine code a port patches or reads, before it patches. A thunk that calls on takes another plugin's hook at its site
 * (RequireChainedCall), one that skips its call skips the hook (RequireSkippingCall, NoteSkippedHook). Both log it. Bytes that are neither the
 * engine's nor a hook stop the game at startup.
 */
namespace RenderGraph::Engine::CodeCheck
{
	using ::Util::ModuleAt;
	using ::Util::CodeAddress::FollowJumps;
	using ::Util::CodeAddress::IsExecutable;
	using ::Util::CodeAddress::IsGameCode;
	using ::Util::CodeAddress::IsOwnCode;
	using ::Util::CodeAddress::IsReadable;

	/** @brief Relative to the game module, for messages. */
	inline std::uintptr_t Offset(std::uintptr_t a_site) noexcept { return a_site - REL::Module::get().base(); }

	/** @brief The byte at a_site must be E8 or E9. */
	inline std::uintptr_t BranchTarget(std::uintptr_t a_site) noexcept
	{
		std::int32_t relative = 0;
		std::memcpy(&relative, reinterpret_cast<const void*>(a_site + 1), sizeof(relative));
		return a_site + 5 + relative;
	}

	/** @brief The file name of the module a_address leads to, or the address when it is in no module. */
	inline std::string ModuleName(std::uintptr_t a_address)
	{
		a_address = FollowJumps(a_address);
		if (const auto module = ModuleAt(a_address))
			return ::Util::ModuleFileName(module);
		return fmt::format("{:#x} ({})", a_address, IsExecutable(a_address) ? "generated code" : "no module");
	}

	/** @brief In the game's code section. IsGameCode takes the whole module. */
	inline bool InGameCode(std::uintptr_t a_address) noexcept
	{
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		return a_address >= text.address() && a_address < text.address() + text.size();
	}

	/**
	 * @brief Whether a_address leads into a loaded module that is not the game (CS's own counts too), or into code made at run time, such as a
	 * plugin's trampoline.
	 */
	inline bool IsHook(std::uintptr_t a_address) noexcept
	{
		const auto address = FollowJumps(a_address);
		return ModuleAt(address) ? !IsGameCode(address) : IsExecutable(address);
	}

	inline bool StartsWithHook(std::uintptr_t a_address) noexcept
	{
		const auto* code = reinterpret_cast<const std::uint8_t*>(a_address);
		return (code[0] == 0xE9 || (code[0] == 0xFF && code[1] == 0x25)) && IsHook(a_address);
	}

	/** @brief The first rel32 call or jump in [a_begin, a_end) that goes to another plugin's module, or 0. */
	inline std::uintptr_t ForeignBranchIn(std::uintptr_t a_begin, std::uintptr_t a_end) noexcept
	{
		for (auto at = a_begin; at + 5 <= a_end; ++at) {
			const auto op = *reinterpret_cast<const std::uint8_t*>(at);
			if (op != 0xE8 && op != 0xE9)
				continue;
			const auto target = BranchTarget(at);
			// These bytes only look like a branch.
			if (InGameCode(target) || !IsExecutable(target))
				continue;
			// Code in no module is left out: CS puts stubs of its own there, and nothing tells them from a plugin's.
			const auto to = FollowJumps(target);
			if (ModuleAt(to) && !IsOwnCode(to) && !IsGameCode(to))
				return at;
		}
		return 0;
	}

	struct Branch
	{
		std::uintptr_t site = 0;
		std::uintptr_t next = 0;    // past the instruction
		std::uintptr_t target = 0;  // where it leads, not through jumps
	};

	/** @brief The first call or jump in [a_begin, a_end) out of the game's code, by a relative or an indirect address. Its site is 0 without one. */
	inline Branch NextBranchOut(std::uintptr_t a_begin, std::uintptr_t a_end) noexcept
	{
		for (auto at = a_begin; at + 5 <= a_end; ++at) {
			const auto* code = reinterpret_cast<const std::uint8_t*>(at);
			Branch branch{ .site = at };
			if (code[0] == 0xE8 || code[0] == 0xE9) {
				branch.next = at + 5;
				branch.target = BranchTarget(at);
			} else if (code[0] == 0xFF && (code[1] == 0x15 || code[1] == 0x25) && at + 6 <= a_end) {
				branch.next = at + 6;
				const auto holds = BranchTarget(at + 1);
				// A hook keeps its address in its own memory or behind the jump. Elsewhere in the game it is the engine's call of an import.
				if ((IsGameCode(holds) && (holds < a_begin || holds >= a_end)) || !IsReadable(holds, sizeof(branch.target)))
					continue;
				std::memcpy(&branch.target, reinterpret_cast<const void*>(holds), sizeof(branch.target));
			} else {
				continue;
			}
			// Otherwise these bytes only look like a branch.
			if (!InGameCode(branch.target) && IsExecutable(branch.target))
				return branch;
		}
		return {};
	}

	/** @brief Where the call or jump at a_site leads, through jumps, when that is outside the game's code. Else 0. */
	inline std::uintptr_t BranchOut(std::uintptr_t a_site) noexcept
	{
		const auto target = FollowJumps(*reinterpret_cast<const std::uint8_t*>(a_site) == 0xE8 ? BranchTarget(a_site) : a_site);
		return IsExecutable(target) && !InGameCode(target) ? target : 0;
	}

	/** @brief Who may have patched a_site, for messages. */
	inline std::string PatcherOf(std::uintptr_t a_site)
	{
		const auto target = BranchOut(a_site);
		return target ? "it was patched by " + ModuleName(target) : std::string("another plugin may have patched it");
	}

	/** @brief Why a_site is not a rel32 branch with a_opcode (0xE8 for a call, 0xE9 for a jump), or empty. */
	inline std::string BranchProblem(std::uintptr_t a_site, std::uint8_t a_opcode)
	{
		const auto found = *reinterpret_cast<const std::uint8_t*>(a_site);
		if (found == a_opcode)
			return {};
		return fmt::format("at {:#x} is not the engine's code (byte {:#04x}, not {:#04x}); {}", Offset(a_site), found, a_opcode, PatcherOf(a_site));
	}

	/** @brief Whether a_site is still a_opcode (0xE8 call, 0xE9 jump) into the game's code. Otherwise logs who patched it. For a port that then stays out. */
	inline bool IsEngineBranch(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::uint8_t a_opcode)
	{
		if (const auto problem = BranchProblem(a_site, a_opcode); !problem.empty()) {
			logger::warn("[{}] {} {}", a_port, a_what, problem);
			return false;
		}
		const auto target = BranchTarget(a_site);
		if (InGameCode(target))
			return true;
		logger::warn("[{}] {} at {:#x} is hooked by {}", a_port, a_what, Offset(a_site), ModuleName(target));
		return false;
	}

	/** @brief Why the code at a_site is not a_bytes, or empty. */
	inline std::string BytesProblem(std::uintptr_t a_site, std::span<const std::uint8_t> a_bytes)
	{
		if (std::memcmp(reinterpret_cast<const void*>(a_site), a_bytes.data(), a_bytes.size()) == 0)
			return {};
		return fmt::format("at {:#x} is not the engine's code; {}", Offset(a_site), PatcherOf(a_site));
	}

	/** @brief What is wrong with a call that reaches neither a_engine, as LeadsTo, nor a hook. */
	inline std::string CallProblem(std::uintptr_t a_site, std::uintptr_t a_target, std::uintptr_t a_engine)
	{
		return fmt::format("at {:#x} calls {} instead of the engine's {}; this is not the engine's code and not a plugin's hook", Offset(a_site),
			InGameCode(a_target) ? fmt::format("{:#x}", Offset(a_target)) : ModuleName(a_target), a_engine ? fmt::format("{:#x}", Offset(a_engine)) : std::string("function"));
	}

	/** @brief Whether a_target is the engine's a_engine, through jumps too. With 0: any function in the game's code. */
	inline bool LeadsTo(std::uintptr_t a_target, std::uintptr_t a_engine) noexcept
	{
		return a_engine ? a_target == a_engine || FollowJumps(a_target) == a_engine : InGameCode(a_target);
	}

	/** @brief Fatal with a_problem, unless that is empty. */
	inline void Require(std::string_view a_port, std::string_view a_what, const std::string& a_problem)
	{
		if (!a_problem.empty())
			::RenderGraph::Fatal(a_port, fmt::format("{} {}", a_what, a_problem));
	}

	/**
	 * @brief For a thunk that calls whatever the call at a_site holds. Fatal unless that is a_engine, as LeadsTo, or another module's hook. Returns
	 * whether it is a hook.
	 */
	inline bool RequireChainedCall(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::uintptr_t a_engine = 0)
	{
		Require(a_port, a_what, BranchProblem(a_site, 0xE8));
		const auto target = BranchTarget(a_site);
		if (LeadsTo(target, a_engine))
			return false;
		if (IsHook(target)) {
			logger::info("[{}] {} at {:#x} is hooked by {}; CS's hook calls through it", a_port, a_what, Offset(a_site), ModuleName(target));
			return true;
		}
		Require(a_port, a_what, CallProblem(a_site, target, a_engine));
		return false;
	}

	/**
	 * @brief Logs another module's hook at a_target that CS's hook at a_site skips a_when, so the hook a_effect. Once per site. Returns whether
	 * a_target is a hook.
	 */
	inline bool NoteSkippedTarget(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::uintptr_t a_target, std::string_view a_when,
		std::string_view a_effect)
	{
		if (InGameCode(a_target) || !IsHook(a_target))
			return false;
		logger::warn("[{}] {} at {:#x} is hooked by {}; CS skips that call {}, so the hook {}", a_port, a_what, Offset(a_site), ModuleName(a_target), a_when, a_effect);
		return true;
	}

	/** @brief For a thunk that skips its call on some passes. */
	inline bool NoteSkippedHook(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::string_view a_when, std::string_view a_effect)
	{
		const auto op = *reinterpret_cast<const std::uint8_t*>(a_site);
		if (op != 0xE8 && op != 0xE9)
			return false;
		return NoteSkippedTarget(a_port, a_what, a_site, BranchTarget(a_site), a_when, a_effect);
	}

	/** @brief For a thunk that skips its call a_when. Fatal unless a_site calls a_engine or another module's hook. Returns whether it is a hook. */
	inline bool RequireSkippingCall(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::uintptr_t a_engine, std::string_view a_when,
		std::string_view a_effect = "does not run then")
	{
		Require(a_port, a_what, BranchProblem(a_site, 0xE8));
		const auto target = BranchTarget(a_site);
		if (LeadsTo(target, a_engine))
			return false;
		if (NoteSkippedTarget(a_port, a_what, a_site, target, a_when, a_effect))
			return true;
		Require(a_port, a_what, CallProblem(a_site, target, a_engine));
		return false;
	}

	/** @brief Logs each hook of another module in engine code that a patch jumps over a_when. Returns the count. */
	inline std::size_t NoteSkippedBranchesIn(std::string_view a_port, std::string_view a_what, std::uintptr_t a_begin, std::uintptr_t a_end, std::string_view a_when)
	{
		std::size_t found = 0;
		for (auto at = ForeignBranchIn(a_begin, a_end); at; at = ForeignBranchIn(at + 5, a_end)) {
			logger::warn("[{}] {} at {:#x} holds a hook by {} at {:#x}; CS jumps over that code {}, so the hook does not run then", a_port, a_what, Offset(a_begin),
				ModuleName(BranchTarget(at)), Offset(at), a_when);
			++found;
		}
		return found;
	}

	/**
	 * @brief Logs another module's hook at a function entry that CS's detour skips a_when. A Detours detour relocates the hook's jump, so it still
	 * runs when CS calls on.
	 */
	inline bool NoteSkippedEntry(std::string_view a_port, std::string_view a_what, std::uintptr_t a_function, std::string_view a_when)
	{
		if (!StartsWithHook(a_function))
			return false;
		logger::warn("[{}] {} at {:#x} is hooked by {}; CS skips that hook {}", a_port, a_what, Offset(a_function), ModuleName(a_function), a_when);
		return true;
	}

	inline void RequireBytes(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::span<const std::uint8_t> a_bytes)
	{
		Require(a_port, a_what, BytesProblem(a_site, a_bytes));
	}

	inline void RequireBytes(std::string_view a_port, std::string_view a_what, std::uintptr_t a_site, std::initializer_list<std::uint8_t> a_bytes)
	{
		RequireBytes(a_port, a_what, a_site, std::span<const std::uint8_t>(a_bytes.begin(), a_bytes.size()));
	}
}
