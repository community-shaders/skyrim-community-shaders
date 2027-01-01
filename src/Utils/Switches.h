#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief CS's `CS_*` switches, and the other variables CS reads by name (DXVK's, BasicRHI's), read once. Every switch read goes
 * through here; SwitchTable.h lists every name.
 *
 * Every switch is an environment variable. At load, before any switch is read, these are written into the environment, where BasicRHI, DXVK
 * and the Vulkan loader read theirs. The first that sets a variable wins:
 * 1. the environment the game was started with;
 * 2. CommunityShaders.env;
 * 3. CommunityShaders-DCLF.ini.
 *
 * Both files lie beside the log, in `<Documents>\My Games\Skyrim Special Edition\SKSE` (`Skyrim Special Edition GOG` on the GOG build). They hold
 * NAME=value lines, and comment lines that start with '#' or ';'. They exist because Mod Organizer 2 hands the game its own environment block, so switches exported by a launcher script never arrive.
 *
 * Release builds (CS_RELEASE_PROFILE) read a switch the table marks as a lab test (SwitchRegistry::Kind::Test) as unset, unless Set gave it.
 *
 * Each switch keeps the value it had when first read; only Set and SetForCS change it later. Any thread. Each call takes a lock, so keep a
 * hot-path switch in a local static.
 */
namespace Switches
{
	/** @brief The value as first read, empty when unset. */
	std::string Value(std::string_view a_name);

	/** @brief The value as first read, nullopt when no source sets it (an empty value is set). */
	std::optional<std::string> Find(std::string_view a_name);

	bool IsSet(std::string_view a_name);

	bool Equals(std::string_view a_name, std::string_view a_value);

	/** @brief Whether the value is a_value, ignoring ASCII case. */
	bool EqualsNoCase(std::string_view a_name, std::string_view a_value);

	inline bool On(std::string_view a_name) { return Equals(a_name, "1"); }

	inline bool Off(std::string_view a_name) { return Equals(a_name, "0"); }

	/** @brief a_default when unset or not a number. */
	std::uint64_t Number(std::string_view a_name, std::uint64_t a_default = 0);

	/** @brief A comma-separated list with items trimmed and empty items dropped. Empty when unset. */
	std::vector<std::string> List(std::string_view a_name);

	/** @brief The value as a path (values are UTF-8). Empty when unset. */
	std::filesystem::path Path(std::string_view a_name);

	/** @brief Sets a switch for later reads and in the environment (Win32's copy and the C runtime's), so DXVK and the Vulkan loader see it too. */
	void Set(std::string_view a_name, std::string_view a_value);

	/** @brief Sets a switch for CS's own readers only. */
	void SetForCS(std::string_view a_name, std::string_view a_value);

	/** @brief The directory of the two files (the SKSE log directory), outside MO2's virtual file system. */
	std::filesystem::path Directory();

	/** @brief SKSEPlugin_Load, first: CommunityShaders.env into the environment. */
	void ApplyEnvironmentFile();

	/** @brief SKSEPlugin_Load, after ApplyEnvironmentFile: CommunityShaders-DCLF.ini into the environment. */
	void ApplyIniFile();

	/** @brief Every name in CommunityShaders-DCLF.ini. */
	std::vector<std::string> IniNames();
}
