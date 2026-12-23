#pragma once

#include <string_view>

/**
 * @brief What other plugins asked of the engine's D3D11 objects and did not get: a call that was dropped, refused or answered with
 * null. The rest of such a plugin's drawing still works, so each line names the call and not the plugin as a whole. A new entry is
 * logged once, and a summary per plugin with the periodic tripwire report and at exit.
 */
namespace RenderGraph::Engine::Tripwire::PluginGaps
{
	/**
	 * @brief Counts a call from a_caller (a return address; a CS detour's outer caller is looked up). Calls from CS and the game are
	 * not counted. a_interface, a_method and a_reason must be string literals: a repeated call is found by their addresses. a_detail
	 * tells calls of one site apart (an interface ID) and is copied. Any thread.
	 */
	void Note(const void* a_caller, const char* a_interface, const char* a_method, const char* a_reason, std::string_view a_detail = {});

	/** @brief Logs each plugin's entries with their counts, when any changed since the last summary. Any thread. */
	void Report(std::string_view a_reason);
}
