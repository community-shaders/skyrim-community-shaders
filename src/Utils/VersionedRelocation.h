#pragma once

#include <REL/REL.h>
#include <SKSE/Version.h>

#include "Utils/Runtime.h"

namespace Util::VersionedRelocation
{
	/** True on Skyrim AE 1.7.99 or newer. */
	[[nodiscard]] inline bool IsAtLeastAE1799() noexcept
	{
		return REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99);
	}

	/**
	 * Select a value for SE, pre-1.7 AE, or 1.7.99-or-newer AE.
	 */
	template <class T>
	[[nodiscard]] T Select(T a_se, T a_ae, T a_ae1799) noexcept
	{
		if (IsAtLeastAE1799()) {
			return a_ae1799;
		}
		return REL::Module::IsAE() ? a_ae : a_se;
	}

	/** Resolve an Address Library ID whose numeric ID changed in Skyrim 1.7.99. */
	[[nodiscard]] inline std::uintptr_t ResolveID(
		std::uint64_t a_se,
		std::uint64_t a_ae,
		std::uint64_t a_ae1799)
	{
		if (IsAtLeastAE1799()) {
			return REL::ID(a_ae1799).address();
		}
		return REL::RelocationID(a_se, a_ae).address();
	}

	/** @brief Renderer::Begin's call of Main::UpdateJitter. The GOG build and 1.7.99 inline more of the function's start, which moves it. */
	[[nodiscard]] inline std::uintptr_t RendererBeginJitterCall()
	{
		return REL::RelocationID(75460, 77245).address() + Select<std::uintptr_t>(0xE5, Util::Runtime::IsGog() ? 0x133 : 0xE2, 0x133);
	}

	/** @brief Target of the rel32 CALL at a_callSite, or 0 when a_callSite holds no such CALL. */
	[[nodiscard]] inline std::uintptr_t GetCallTarget(std::uintptr_t a_callSite) noexcept
	{
		if (!REL::verify_code(a_callSite, REL::make_pattern<"E8 ?? ?? ?? ??">()))
			return 0;
		std::int32_t displacement{};
		std::memcpy(std::addressof(displacement), reinterpret_cast<const void*>(a_callSite + 1), sizeof(displacement));
		return a_callSite + 5 + displacement;
	}

	/** @brief True if a_callSite holds a rel32 CALL to a_target, i.e. no other plugin or runtime change owns it. */
	[[nodiscard]] inline bool IsCallTo(std::uintptr_t a_callSite, std::uintptr_t a_target) noexcept
	{
		return GetCallTarget(a_callSite) == a_target;
	}

	/** @brief The one rel32 call to a_target in [a_function, a_function + a_length), or 0 if there is none or more than one. */
	[[nodiscard]] inline std::uintptr_t FindOnlyCall(std::uintptr_t a_function, std::size_t a_length, std::uintptr_t a_target) noexcept
	{
		std::uintptr_t found = 0;
		for (std::uintptr_t at = a_function; at + 5 <= a_function + a_length; ++at) {
			if (IsCallTo(at, a_target)) {
				if (found)
					return 0;
				found = at;
			}
		}
		return found;
	}

	/** @brief True if the rel32 CALL at a_callSite targets code outside the game's executable segment, i.e. another plugin's hook. */
	[[nodiscard]] inline bool IsCallHookedByPlugin(std::uintptr_t a_callSite) noexcept
	{
		const auto target = GetCallTarget(a_callSite);
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		return target && (target < text.address() || target >= text.address() + text.size());
	}
}
