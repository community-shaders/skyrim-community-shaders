#pragma once

#include <cstdint>
#include <string_view>

/**
 * @brief The game runtimes CS's engine patches are checked against.
 *
 * On any other runtime the plugin stops the game when it loads. How to write a value that differs between them, next to its site:
 *
 * - the same on every AE build: REL::RelocationID and REL::Relocate;
 * - different from 1.7.99 on: Util::VersionedRelocation::Select(se, ae, ae1799), in DCLF Engine::Offset's ae17 field. 1.7.99 is where
 *   the layout changed; 1.7.104 is the build of that line CS supports;
 * - different on GOG: IsGog() inside the AE value;
 * - code that behaves differently as a whole: REL::Module::IsAE(), or Running().
 *
 * The GOG build, 1.6.1179, is 1.6.1170's code at other addresses: it uses AE's Address Library ids, and the functions CS
 * patches have 1.6.1170's bytes there, except where Steam calls were taken out (Main::Update's render begin, the mouse poll)
 * and in ids 77322 and 84469, which have 1.7's code. Those few sites ask IsGog().
 */
namespace Util::Runtime
{
	/** @brief A runtime CS knows. VR and every other build are Unsupported. */
	enum class Game : std::uint8_t
	{
		Unsupported,
		Se1597,     // SE 1.5.97
		Ae1170,     // AE 1.6.1170
		Ae17104,    // AE 1.7.104
		AeGog1179,  // AE 1.6.1179, the GOG build
	};

	/** @brief The running game. Any thread. */
	inline Game Running() noexcept
	{
		static const Game running = [] {
			if (REL::Module::IsVR())
				return Game::Unsupported;
			const auto version = REL::Module::get().version();
			if (version == REL::Version(1, 5, 97, 0))
				return Game::Se1597;
			if (version == REL::Version(1, 6, 1170, 0))
				return Game::Ae1170;
			if (version == REL::Version(1, 7, 104, 0))
				return Game::Ae17104;
			if (version == REL::Version(1, 6, 1179, 0))
				return Game::AeGog1179;
			return Game::Unsupported;
		}();
		return running;
	}

	/** @brief Whether the running game is the GOG build, whose code differs from 1.6.1170's at a few call sites. */
	inline bool IsGog() noexcept { return Running() == Game::AeGog1179; }

	/** @brief The supported runtimes, for messages. */
	inline constexpr std::string_view kSupported = "SE 1.5.97, AE 1.6.1170, AE 1.7.104 and AE 1.6.1179 GOG";
}
