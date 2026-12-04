#pragma once

#include "RenderGraph/Fatal.h"

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string_view>

/**
* @brief Checks of the engine code a port patches or reads, before it patches. One policy for every port: when the bytes are not
* the engine's (another plugin patched them, or the runtime differs), the game stops at startup with a message that names the port,
* what it checked and the address relative to the module. No port falls back to the engine's path or to lockstep.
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
