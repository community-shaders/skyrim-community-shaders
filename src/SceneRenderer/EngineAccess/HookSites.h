#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace SceneRenderer::HookSites
{
	/**
	 * @brief DCLF's engine hook sites, checked before any hook is written. A hook that chains takes whatever another plugin left at the site,
	 * and one that skips its call skips that plugin's hook with it, logged once per site. An inline patch needs the engine's own bytes. A
	 * conflict stops the game with a message naming the site and the module that holds it, rather than half installed. Sites held by
	 * Community Shaders' own code are not conflicts. Main thread, at PostPostLoad.
	 */

	/** @brief A chained CALL rel32. Any call target is taken. */
	void RequireCall(std::string_view a_name, std::uintptr_t a_site);
	/** @brief A chained CALL rel32 whose thunk skips the call a_when. It must reach a_target or another module's hook. With 0 any target is taken. */
	void RequireSkippingCall(std::string_view a_name, std::uintptr_t a_site, std::string_view a_when, std::uintptr_t a_target = 0);
	/** @brief A chained JMP rel32. Any jump target is taken. */
	void RequireJump(std::string_view a_name, std::uintptr_t a_site);
	/** @brief A function whose detour skips the original a_when. The detour relocates another module's jump at the entry and calls on through it. */
	void RequireSkippingEntry(std::string_view a_name, std::uintptr_t a_function, std::string_view a_when);
	/** @brief Engine bytes an inline patch writes over. */
	void RequireBytes(std::string_view a_name, std::uintptr_t a_site, std::span<const std::uint8_t> a_bytes);
	void RequireKnown(std::string_view a_name, bool a_known);

	/** @brief After install, for a hook that failed to go in although its site passed. */
	void NoteFailed(std::string_view a_name, std::string_view a_why);
	/** @brief a_func is 0 when the attach failed. */
	inline void NoteDetour(std::string_view a_name, std::uintptr_t a_func)
	{
		if (!a_func)
			NoteFailed(a_name, "the detour did not attach");
	}

	/** @brief One line each, or empty. */
	std::string Conflicts();
	std::size_t Checked();

	/** @brief The module a_address leads to, through jumps. */
	std::string ModuleOf(std::uintptr_t a_address);
	std::string BranchTargetModule(std::uintptr_t a_site);
}
