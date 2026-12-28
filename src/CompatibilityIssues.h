#pragma once

/**
 * Mods the user has to act on: ones that conflict with Community Shaders, and ones it requires.
 * To add one, add a row to kKnownMods.
 */
namespace CompatibilityIssues
{
	/**
	 * @brief Looks for known mods on disk, before SKSE has loaded most of them, and logs each problem.
	 * @param errors Gets a message for the user per problem. Any message means Community Shaders must stay off.
	 */
	void ScanAtStartup(std::list<std::string>& errors);

	/**
	 * @brief Looks for every known mod among the loaded plugins, and logs and lists each problem. Community Shaders keeps running.
	 * Finds what the startup check can't: renamed DLLs, and versions that only SKSE knows.
	 * @param skse The interface that SKSE gave Community Shaders at load.
	 */
	void ScanLoadedMods(const SKSE::LoadInterface& skse);

	/** @brief Number of problems ScanLoadedMods found. */
	size_t GetIssueCount();

	/** @brief Draws the problems ScanLoadedMods found: each mod and what to do, with its versions in a tooltip. */
	void DrawIssues();
}
