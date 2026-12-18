#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief CS's `CS_*` switches, and the other variables CS reads by name (DXVK's, BasicRHI's), read once. Every switch read goes
 * through here; src/Testing/SwitchRegistry.cpp lists every name.
 *
 * A switch's value comes from the first of:
 * 1. the environment. CommunityShaders.env beside the log (ApplyEnvironmentFile) and a test configuration's [env] are written
 *    into it at load, before any switch is read;
 * 2. a test configuration's [dclf_ini] (SetFileValue);
 * 3. the switches file, `<Documents>\My Games\Skyrim Special Edition\SKSE\CommunityShaders-DCLF.ini` (`Skyrim Special Edition GOG` on the GOG build), a flat `NAME=value` file.
 *
 * The file exists because the game does not reliably inherit the environment of whatever started it: Mod Organizer 2 hands the
 * game its own environment block, so switches exported by a launcher script never arrive.
 *
 * Release builds (CS_RELEASE_PROFILE) read a switch the table marks as a lab test (SwitchRegistry::Kind::Test) as unset.
 *
 * Each switch keeps the value it had when first read; only Set changes it later. Any thread. Each call takes a lock, so keep a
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

	/** @brief Whether the switch is "1", an opt-in. */
	inline bool On(std::string_view a_name) { return Equals(a_name, "1"); }

	/** @brief Whether the switch is "0", an opt-out of a default. */
	inline bool Off(std::string_view a_name) { return Equals(a_name, "0"); }

	/** @brief a_default when unset or not a number. */
	std::uint64_t Number(std::string_view a_name, std::uint64_t a_default = 0);

	/** @brief A comma-separated list with items trimmed and empty items dropped. Empty when unset. */
	std::vector<std::string> List(std::string_view a_name);

	/** @brief The value as a path (values are UTF-8). Empty when unset. */
	std::filesystem::path Path(std::string_view a_name);

	/**
	 * @brief Sets a switch in the environment (Win32's copy and the C runtime's, so DXVK and the Vulkan loader see it too) and in
	 * the cache, so later reads return a_value. The test configuration's [env] and the graphics API's boot choice use it.
	 */
	void Set(std::string_view a_name, std::string_view a_value);

	/** @brief Set, unless the real environment already has the variable (it wins): false then. */
	bool SetUnlessInEnvironment(std::string_view a_name, std::string_view a_value);

	/** @brief The directory the switches file lives in (the SKSE log directory), outside MO2's virtual file system. */
	std::filesystem::path Directory();

	/**
	 * @brief SKSEPlugin_Load, first: CommunityShaders.env beside the log, one NAME=value per line, '#' for comments, written into the
	 * environment. A variable the real environment already has wins. Unlike the switches file it reaches DXVK and the Vulkan loader,
	 * which read only the environment.
	 */
	void ApplyEnvironmentFile();

	/**
	 * @brief SKSEPlugin_Load, before any switch is read: a value served as though the switches file set it (the test configuration's
	 * dclf_ini). It wins over the file; the environment still wins over it.
	 */
	void SetFileValue(std::string_view a_name, std::string_view a_value);

	/** @brief Every name the switches file sets, and every SetFileValue name. */
	std::vector<std::string> FileNames();
}
