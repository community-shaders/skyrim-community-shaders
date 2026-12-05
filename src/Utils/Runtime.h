#pragma once

#include <cstdint>
#include <string>
#include <string_view>

/**
 * @brief The game runtimes CS's engine patches are checked against, and the gate each port installs behind.
 *
 * A port that patches engine code (call sites inside functions, byte checks, field offsets) names the runtimes its sites were
 * checked on. On any other runtime it stays off with one log line. Offsets that differ between runtimes are written as
 * Util::VersionedRelocation::Select(se, ae, ae1799) next to the site (DCLF: Engine::Offset's ae17 field).
 */
namespace Util::Runtime
{
	/** @brief A runtime CS knows. VR and every other build are Unsupported. */
	enum class Game : std::uint8_t
	{
		Unsupported,
		Se1597,   // SE 1.5.97
		Ae1170,   // AE 1.6.1170
		Ae17104,  // AE 1.7.104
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
			return Game::Unsupported;
		}();
		return running;
	}

	/** @brief A set of runtimes, one bit per Game. */
	using Set = std::uint32_t;
	constexpr Set Bit(Game a_game) noexcept { return Set{ 1 } << static_cast<std::uint32_t>(a_game); }
	inline constexpr Set kSe1597 = Bit(Game::Se1597);
	inline constexpr Set kAe1170 = Bit(Game::Ae1170);
	inline constexpr Set kAe17104 = Bit(Game::Ae17104);
	/** @brief SE 1.5.97 and AE 1.6.1170. */
	inline constexpr Set kSeAe = kSe1597 | kAe1170;
	/** @brief Every runtime CS knows. */
	inline constexpr Set kAll = kSe1597 | kAe1170 | kAe17104;

	/** @brief Whether the running game is in a_set. */
	inline bool In(Set a_set) noexcept { return (a_set & Bit(Running())) != 0; }

	/** @brief The runtimes in a_set, for log lines ("SE 1.5.97, AE 1.6.1170 and AE 1.7.104"). */
	std::string Names(Set a_set);

	/**
	 * @brief Whether a port whose sites were checked on a_checked installs on the running game. Otherwise logs one line naming the
	 * port, the runtimes it was checked on and the running game's version, and the port stays off.
	 */
	bool Gate(std::string_view a_port, Set a_checked);
}
