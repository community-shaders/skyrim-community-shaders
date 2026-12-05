#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace DCLF::HookSites
{
	/**
	 * @brief DCLF's engine hook sites, checked before any hook is written.
	 *
	 * A hook that chains takes whatever another plugin left at the site. A hook that skips its call on some paths takes another
	 * plugin's hook too and skips it with the call, logged once per site. An inline patch needs the engine's own bytes.
	 * A conflict leaves DCLF off with an error naming the site and the module that holds it, rather than half installed.
	 * Half installs have stalled the retirement chain before, when a producer went in without its consumer.
	 * Sites held by Community Shaders' own code are not conflicts. Main thread, at PostPostLoad.
	 */

	/** @brief A chained CALL rel32. Any call target is taken. */
	void RequireCall(std::string_view a_name, std::uintptr_t a_site);
	/**
	 * @brief A chained CALL rel32 whose thunk skips the call a_when. Another module's hook there is skipped with it, which is logged
	 * with the module's name. The call must reach a_target, or such a hook; with 0 any target is taken.
	 */
	void RequireSkippingCall(std::string_view a_name, std::uintptr_t a_site, std::string_view a_when, std::uintptr_t a_target = 0);
	/** @brief A chained JMP rel32. Any jump target is taken. */
	void RequireJump(std::string_view a_name, std::uintptr_t a_site);
	/**
	 * @brief A chained CALL rel32 whose thunk always calls on. It must reach a_target or another module's hook, which the thunk calls
	 * through (logged with the module).
	 */
	void RequireChainedCall(std::string_view a_name, std::uintptr_t a_site, std::uintptr_t a_target);
	/** @brief A chained JMP rel32, likewise. */
	void RequireChainedJump(std::string_view a_name, std::uintptr_t a_site, std::uintptr_t a_target);
	/** @brief A chained JMP rel32 whose thunk skips the jump a_when, like RequireSkippingCall. */
	void RequireSkippingJump(std::string_view a_name, std::uintptr_t a_site, std::string_view a_when, std::uintptr_t a_target = 0);
	/**
	 * @brief A vtable slot whose hook (write_vfunc, which calls the slot's old function on) skips it a_when. The slot must hold a_engine
	 * (with 0 any function in the game's image) or another module's hook, which is skipped with it and logged.
	 */
	void RequireSkippingSlot(std::string_view a_name, std::uintptr_t a_vtable, std::size_t a_index, std::string_view a_when, std::uintptr_t a_engine = 0);
	/**
	 * @brief A function whose detour skips the original a_when. An entry that already jumps to another module's hook is taken: the
	 * detour relocates the jump and calls on through it, and the skip is logged.
	 */
	void RequireSkippingEntry(std::string_view a_name, std::uintptr_t a_function, std::string_view a_when);
	/** @brief Engine bytes an inline patch writes over. They must be as reverse engineered. */
	void RequireBytes(std::string_view a_name, std::uintptr_t a_site, std::span<const std::uint8_t> a_bytes);
	/** @brief A required site whose address this runtime lacks. */
	void RequireKnown(std::string_view a_name, bool a_known);

	/** @brief After install, a hook that failed to go in although its site passed. */
	void NoteFailed(std::string_view a_name, std::string_view a_why);
	/** @brief A detour's install result. Its func is 0 when the attach failed. */
	inline void NoteDetour(std::string_view a_name, std::uintptr_t a_func)
	{
		if (!a_func)
			NoteFailed(a_name, "the detour did not attach");
	}

	/** @brief The conflicts recorded so far, one line each, or empty. */
	std::string Conflicts();
	/** @brief How many sites were checked. */
	std::size_t Checked();

	/** @brief Where a_address leads, through JMP rel32s and absolute-jump trampolines. */
	std::uintptr_t Resolve(std::uintptr_t a_address);
	/** @brief The module Resolve(a_address) lies in. */
	std::string ModuleOf(std::uintptr_t a_address);
	/** @brief The module the CALL or JMP rel32 at a_site leads to. */
	std::string BranchTargetModule(std::uintptr_t a_site);
}
